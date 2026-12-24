#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
set -eu
here=$(cd "$(dirname "$0")" && pwd)
app="${1:-$here/../out}/Hephaestus Thermal.app"
mkdir -p "$app/Contents/MacOS"
cat > "$app/Contents/Info.plist" <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleIdentifier</key><string>io.github.pipigaui.hephaestus.thermal</string>
<key>CFBundleExecutable</key><string>HephaestusThermal</string>
<key>CFBundleName</key><string>Hephaestus Thermal</string>
<key>CFBundleShortVersionString</key><string>1.0</string>
<key>CFBundleVersion</key><string>1</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>LSMinimumSystemVersion</key><string>14.0</string>
<key>NSHighResolutionCapable</key><true/>
</dict></plist>
EOF
xcrun -sdk macosx clang++ -std=c++17 -fobjc-arc -O2 -arch arm64 -mmacosx-version-min=14.0 \
  -framework AppKit -framework IOKit "$here/HephaestusThermal.mm" -o "$app/Contents/MacOS/HephaestusThermal"
codesign --force --sign - "$app"
codesign --verify --strict "$app"
printf '%s\n' "$app"
