# Builds the engine and puts all a player's PC needs in <folder>: build.ps1 <folder>
# Needs vcpkg, LLVM, Python 3.13, CMake, Ninja and the Windows SDK. NX_VCPKG: the libraries of vcpkg.json (default: installed in build/vcpkg)
param([Parameter(Mandatory)][string]$out)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
$ProgressPreference = 'SilentlyContinue'
$out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($out)
Set-Location $PSScriptRoot
function run { & $args[0] $args[1..$args.Length]; if ($LASTEXITCODE) { throw "$args : $LASTEXITCODE" } }

$libraries = $env:NX_VCPKG
if (!$libraries) {
  run vcpkg install --triplet x64-windows-release "--x-install-root=$PWD/build/vcpkg"
  $libraries = "$PWD/build/vcpkg/x64-windows-release"
}
$llvm = Split-Path (Get-Command clang).Source
$rc = (Get-ChildItem "${env:ProgramFiles(x86)}/Windows Kits/10/bin/*/x64/rc.exe" | Select-Object -Last 1).DirectoryName
$env:PATH = "$rc;$env:PATH"  # (Microsoft's linker calls it)
$python = (Get-Command python).Source
run python pipeline/ir.py
run cmake --preset default -B build/hub/cmake "-DPython3_EXECUTABLE=$($python.Replace('\', '/'))" -DNX_GAME= "-DNX_VCPKG_INSTALLED=$($libraries.Replace('\', '/'))"
run cmake --build build/hub/cmake --target nxshader nxxlate nxrt koi_engine

if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory "$out/bin", "$out/lib", "$out/runtime64/hle", "$out/build/engine", "$out/build/hub/nxshader", "$out/build/texpipe" | Out-Null
Copy-Item build/engine/koi_engine.exe, build/engine/koi_engine.lib, "$libraries/bin/*.dll" "$out/build/engine/"
Copy-Item build/hub/nxshader/nxxlate.exe, "$libraries/bin/*.dll" "$out/build/hub/nxshader/"
Copy-Item -Recurse nx.py, pipeline, tools, games, LICENSE, README.md, docs $out
Copy-Item third_party/eden/LICENSE.txt "$out/LICENSE-GPL-3.0.txt"
Copy-Item runtime64/hle/*.c "$out/runtime64/hle/"  # which functions of the games have a native version (tools/hle/hlehash.py)
Copy-Item -Recurse runtime64/cpu_ir "$out/runtime64/"
Copy-Item runtime64/*.h "$out/runtime64/"
run clang -O2 -shared -o "$out/build/texpipe/yaz0.dll" tools/texpipe/yaz0.c
Remove-Item "$out/tools/texpipe/yaz0.c", "$out/build/texpipe/*" -Exclude yaz0.dll

# What compiles a game on the player's PC
Copy-Item "$llvm/clang.exe", "$llvm/lld-link.exe" "$out/bin/"
$headers = "lib/clang/$((& clang -dumpversion).Split('.')[0])/include"
New-Item -ItemType Directory "$out/$headers" | Out-Null
Copy-Item "$llvm/../$headers/*.h" "$out/$headers/"

$version = '3.13.17'
if (!(Test-Path build/python.zip)) { Invoke-WebRequest "https://www.python.org/ftp/python/$version/python-$version-embed-amd64.zip" -OutFile build/python.zip }
Expand-Archive -Force build/python.zip "$out/bin"
Remove-Item "$out/bin/pythonw.exe"
"python313.zip`r`n.`r`n../lib/site-packages`r`n" | Set-Content -NoNewline "$out/bin/python313._pth"
run python -m pip install --quiet --disable-pip-version-check --no-compile --target "$out/lib/site-packages" -r requirements.txt
run "$out/bin/python.exe" -m compileall -q "$out/lib/site-packages" "$out/pipeline" "$out/tools" "$out/games" "$out/nx.py"

# They start with nothing but what is in the folder
$env:PATH = "$env:SystemRoot\System32"
Set-Location "$out/tools/texpipe"
run "$out/bin/python.exe" -c 'import nsz.nut.Keys, nsz.Fs.Nca, capstone, unicorn, numpy, zstandard, lz4.frame, sys; sys.path.insert(0, "."); import nxfmt; assert nxfmt._yaz0_native()'
$said = (& cmd /c "`"$out\build\engine\koi_engine.exe`" 2>&1") -join ' '
if ($said -notmatch 'NX_GAME_PACK: the folder') { throw "koi_engine does not start: $said" }
$global:LASTEXITCODE = 0
'{0:N0} MB' -f ((Get-ChildItem -Recurse $out | Measure-Object Length -Sum).Sum / 1MB)
