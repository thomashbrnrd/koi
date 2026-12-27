#!/bin/bash
# Makes a Mac app of a game with nxnative: prepare.sh <Koï's data folder> <title ID> <prod.keys> <language, or nothing> <file of the game>…
# Prints nxnative's progress, one JSON object a line. Exit codes of its own: 10 no Xcode, 11 disk full, 12 no network.
set -eo pipefail
nxnative=eeb4d2e2d5061401ec06951b5b29f3e81cee6ca5
data=$1 id=$2 keys=$3 language=$4
shift 4
engine="$data/engine" tools="$data/engine/tools" source="$data/engine/$nxnative" work="$data/work/$id"
say() { printf '{"ev":"setup","step":"%s"}\n' "$1"; }

for xcode in "$(xcode-select -p 2>/dev/null)" /Applications/Xcode.app/Contents/Developer; do
  [ -x "$xcode/usr/bin/xcodebuild" ] && export DEVELOPER_DIR=$xcode && break
done
[ -n "$DEVELOPER_DIR" ] && major=$(xcodebuild -version 2>/dev/null | sed -n 's/^Xcode \([0-9]*\).*/\1/p') && [ "${major:-0}" -ge 27 ] || exit 10

mkdir -p "$engine" "$work" "$data/games"
exec 2> "$work/errors.log"
caffeinate -i -w $$ &  # the Mac stays awake until the end
size=$(du -Lck "$@" | tail -1 | cut -f1)
free=$(df -k "$data" | awk 'END { print $4 }')
[ "$free" -gt $((size * 2 + 10000000)) ] || exit 11

if ! xcrun metal --version >/dev/null 2>&1; then
  say metal
  xcodebuild -downloadComponent MetalToolchain >&2 || exit 12
fi
if [ ! -e "$tools/ready" ]; then  # Python and two tools, in Koï's folder only
  say tools
  curl -fsSL --retry 3 -o "$engine/micromamba" https://github.com/mamba-org/micromamba-releases/releases/download/2.10.0-1/micromamba-osx-arm64 || exit 12
  echo "488515013ecdeb3756bb81439a58d612866abecd0b3f3bbbc69de5e31a04efff  $engine/micromamba" | shasum -a 256 -c - >&2
  chmod +x "$engine/micromamba"
  rm -rf "$tools"
  "$engine/micromamba" create -y -q --no-rc -r "$engine/packages" -p "$tools" --override-channels -c conda-forge python=3.14 pip zstd glslang >&2 || exit 12
  "$tools/bin/python" -m pip install -q --no-input lz4 'capstone>=5,<6' fonttools nsz zbic >&2 || exit 12
  rm -rf "$engine/packages" "$engine/micromamba"
  touch "$tools/ready"
fi
if [ ! -d "$source" ]; then
  say engine
  rm -rf "$engine/new" && mkdir "$engine/new"
  curl -fsSL --retry 3 "https://codeload.github.com/seedds/nxnative/tar.gz/$nxnative" | tar xz -C "$engine/new" --strip-components 1 || exit 12
  mv "$engine/new" "$source"
fi

rm -rf "$work/files" && mkdir "$work/files"
for file in "$@"; do ln -sf "$file" "$work/files/"; done
app=org.nxnative.$id  # what the game keeps; it sends its list of shaders to nxnative's community unless told not to
defaults read "$app" prewarm.upload >/dev/null 2>&1 || defaults write "$app" prewarm.upload -bool false
export PATH="$tools/bin:$PATH" PYTHONNOUSERSITE=1
exec python "$source/scripts/build_ipa_from_nsp.py" "$work/files" -k "$keys" --title-id "$id" --platform mac-app --progress json \
  ${language:+--language "$language"} --work-dir "$work/build" --no-keep-extracted -o "$data/games/$id.app"
