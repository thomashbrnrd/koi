#!/bin/bash
# measure.sh <race|walk> <name> [VAR=value …]: plays the scene of a game's notes on a PC over SSH and measures 30 s of it (see README.md)
set -e
cd "$(dirname "$0")"
pc=${KOI_PC:?the PC to measure on, as ssh takes it: KOI_PC=me@my-pc}; dir=${KOI_DIR:-C:/koi-measure}
scene=$1 name=$2; shift 2
case $scene in
  race) title=0100152000022000 boot=18 play="A" # the first track, once its introduction is over
    path="L&R .2;wait 3.5;A;wait 2.5;A;wait 2;A;wait 2;A;wait 2;A;wait 2;A;wait 2;A;wait 1.5;A;wait 1.5;A;wait 1.5;A;wait 3;A;wait 1.5;A;wait 14" ;;
  walk) title=01007ef00011e000 boot=13 play="fwd&camR" path="A;wait 3;A;wait 5;A;wait 19" ;; # from the save
  *) echo "race or walk"; exit 1 ;;
esac
mkdir -p ../../build/measure; out=$(cd ../../build/measure && pwd)
win() { ssh "$pc" "$1" | iconv -c -t utf-8; }
inputs() { win "\"%LOCALAPPDATA%\\Programs\\Koi\\engine\\bin\\python.exe\" $dir/inputs.py \"$1\""; }
ssh "$pc" "if not exist \"${dir//\//\\}\" mkdir \"${dir//\//\\}\""; scp -q pc/* "$pc:$dir/"
vars="set NX_FULLSCREEN=1& set NX_RES=1& "; for v in "$@"; do vars+="set $v& "; done
win "powershell -NoProfile -ExecutionPolicy Bypass -File $dir/session.ps1 \"${vars}call ${dir//\//\\}\\play.cmd $title $KOI_ENGINE\""
sleep $boot; inputs "$path"
inputs "$play $((${SEC:-30} + 8));shot $name;quit" & sleep 2
win "powershell -NoProfile -ExecutionPolicy Bypass -File $dir/pace.ps1 koi_engine ${SEC:-30}"; wait
scp -q "$pc:$dir/pace.times" $out/$name.times; scp -q "$pc:$dir/play.log" $out/$name.log; scp -q "$pc:$dir/ctl/$name.png" $out/
python3 pace.py $out/$name.times; grep -aE "FATAL|^exit" $out/$name.log
echo "look at $out/$name.png: a run that stayed in a menu gives fine figures too"
