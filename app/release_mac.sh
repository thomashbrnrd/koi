#!/bin/sh
# Builds what is given to players: build/Koi-Mac.dmg, of the version $KOI_VERSION.
set -e
cd "$(dirname "$0")"
app=$(./build.sh | tail -1)
folder=$(mktemp -d)
ditto "$app" "$folder/Koi.app"
ln -s /Applications "$folder/Applications"
hdiutil create -quiet -ov -volname "Koï" -srcfolder "$folder" -format UDZO ../build/Koi-Mac.dmg
rm -r "$folder"
