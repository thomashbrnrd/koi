#!/bin/sh
# Builds build/Koi.app, with its engine in it (engine/build.sh).
set -e
cd "$(dirname "$0")"
version=${KOI_VERSION:-0.0.0-dev}
app=../build/Koi.app/Contents
rm -rf "$app"
mkdir -p "$app/MacOS" "$app/Resources" ../build/Koi.iconset
clang++ -std=c++20 -O2 -Wall -Wextra -fobjc-arc -mmacosx-version-min=15.0 main.cpp games.cpp aes.cpp shell_mac.mm -framework Cocoa -framework WebKit -framework GameController -framework IOSurface -framework QuartzCore -lz -o "$app/MacOS/Koi"
cp -R web covers.txt prepare.py "$app/Resources/"
[ -z "$KOI_VERSION" ] || printf %s "$KOI_VERSION" > "$app/Resources/version"
../engine/build.sh "$PWD/$app/Resources/engine"
swift icon.swift icon.svg ../build/Koi.iconset
iconutil -c icns ../build/Koi.iconset -o "$app/Resources/Koi.icns"
cat > "$app/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>Koï</string>
  <key>CFBundleIdentifier</key><string>local.koi.launcher</string>
  <key>CFBundleDevelopmentRegion</key><string>en</string>
  <key>CFBundleLocalizations</key><array><string>en</string><string>fr</string></array>
  <key>CFBundleExecutable</key><string>Koi</string>
  <key>CFBundleIconFile</key><string>Koi</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>${version%%-*}</string>
  <key>LSMinimumSystemVersion</key><string>15.0</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
  <key>NSHighResolutionCapable</key><true/>
</dict>
</plist>
PLIST
codesign --force --sign - "$(dirname "$app")"
echo "$(cd .. && pwd)/build/Koi.app"
