#!/bin/bash
# Installs a game: prepare.sh <Koï's engine> <Koï's data folder> <title ID> <prod.keys> <file of the game>…
# Prints the progress, {"frac": 0 to 1} a line. Exit code of its own: 11 disk full.
set -eo pipefail
engine=$1 data=$2 id=$3 keys=$4
shift 4
work="$data/work/$id"

mkdir -p "$work" "$data/games"
exec 2> "$work/errors.log"
caffeinate -i -w $$ &  # the Mac stays awake until the end
if [ ! -d "$work/data/$id" ]; then  # else a second try, with the files already there
  rm -rf "$work/data"
  size=$(du -Lck "$@" | tail -1 | cut -f1)
  free=$(df -k "$data" | awk 'END { print $4 }')
  [ "$free" -gt $((size * 21 / 20 + 3000000)) ] || exit 11
fi

tools="$engine/build/work/env/bin"
export NX_HOME="$work" NX_KEYS="$keys" NX_PYTHON="$tools/python" PATH="$tools:/usr/bin:/bin" PYTHONNOUSERSITE=1
"$tools/python" "$engine/nx.py" install "$id" "$@"
rm -rf "$data/games/$id"
mv "$work/game" "$data/games/$id"
