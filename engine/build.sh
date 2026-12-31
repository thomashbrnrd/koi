#!/bin/bash
# Builds the engine and puts all a player's Mac needs in <folder>: build.sh <folder>
# NX_PREFIX: the libraries of environment.yml (default: build/env)
set -eo pipefail
out=$1
cd "$(dirname "$0")"
env=${NX_PREFIX:-$PWD/build/env}
[ -x "$env/bin/python" ] || { echo "No libraries in $env: micromamba create -y -p engine/build/env -f engine/environment.yml" >&2; exit 1; }
export NX_PREFIX="$env" MACOSX_DEPLOYMENT_TARGET=15.0 PYTHONNOUSERSITE=1
PATH="$env/bin:$PATH" "$env/bin/python" nx.py engine >&2

rm -rf "$out"
mkdir -p "$out"/{bin,lib,runtime64/hle,build/engine,build/hub/nxshader,build/texpipe}
cp build/engine/koi_engine "$out/build/engine/"
cp build/hub/nxshader/nxxlate "$out/build/hub/nxshader/"
cp "$env/bin/python3.13" "$env/bin/spirv-cross" "$out/bin/"
ln -s python3.13 "$out/bin/python"
rsync -a --exclude __pycache__ nx.py pipeline tools games LICENSE README.md docs third_party/eden/LICENSE.txt "$out/"
mv "$out/LICENSE.txt" "$out/LICENSE-GPL-3.0.txt"
cp runtime64/hle/*.c "$out/runtime64/hle/"  # which functions of the games have a native version (tools/hle/hlehash.py)
rsync -a --exclude __pycache__ --exclude test --exclude idlelib --exclude tkinter --exclude turtledemo --exclude ensurepip --exclude pydoc_data \
  --exclude 'config-3.13*' --exclude conda-site.pth --exclude '_tkinter*' --exclude '_test*' --exclude '/python3.13/site-packages/pip*' --exclude '/python3.13/site-packages/PIL' \
  --exclude '/python3.13/site-packages/pillow*' --exclude '/python3.13/site-packages/unicorn*' "$env/lib/python3.13" "$out/lib/"
clang -O2 -shared -o "$out/build/texpipe/yaz0.dll" tools/texpipe/yaz0.c
clang -O2 -o "$out/build/a32" tools/a32/a32.c
rm "$out/tools/texpipe/yaz0.c" "$out/tools/a32/a32.c"

# The libraries of all these programs, and theirs
found=1
while [ -n "$found" ]; do
  found=
  for name in $(find "$out" -type f \( -perm +111 -o -name '*.so' -o -name '*.dylib' -o -name '*.dll' \) -exec otool -L {} + | grep -oE '@rpath/[^ ]+' | sort -u | cut -c8-); do
    [ -e "$out/lib/$name" ] || [ ! -e "$env/lib/$name" ] || { cp "$env/lib/$name" "$out/lib/"; found=1; }
  done
done
install_name_tool -rpath "$env/lib" @executable_path/../../lib "$out/build/engine/koi_engine"
strip -S "$out/build/engine/koi_engine" "$out/build/hub/nxshader/nxxlate"
"$env/bin/python" - "$env" > "$out/LIBRARIES.txt" <<'PY'
import glob, importlib.metadata, json, sys
for p in sorted(glob.glob(sys.argv[1] + '/conda-meta/*.json')):
    m = json.load(open(p))
    print(m['name'], m['version'], m.get('license', ''), sep='\t')
for d in sorted(importlib.metadata.distributions(), key=lambda d: d.name.lower()):
    print(d.name, d.version, d.metadata['License-Expression'] or (d.metadata['License'] or '').split('\n')[0], sep='\t')
PY
# Compiled now, and never again: a write in the app would break its signature
"$out/bin/python" -m compileall -q --invalidation-mode unchecked-hash "$out/lib/python3.13" "$out/pipeline" "$out/tools" "$out/games" "$out/nx.py" >&2
find "$out" -type f \( -perm +111 -o -name '*.so' -o -name '*.dylib' -o -name '*.dll' \) -print0 | while IFS= read -r -d '' f; do
  file -b "$f" | grep -q Mach-O && codesign --force --sign - "$f" 2>/dev/null
done
# Both start with nothing but what is in the folder
(cd / && env -i "$out/build/engine/koi_engine" 2>&1 || true) | grep -q 'NX_GAME_PACK: the folder' || { echo "koi_engine does not start" >&2; exit 1; }
(cd "$out/tools/texpipe" && env -i "$out/bin/python" -s -c 'import nsz.nut.Keys, nsz.Fs.Nca, capstone, numpy, zstandard, lz4.frame, nxfmt; assert nxfmt._yaz0_native()')
du -sh "$out" >&2
