# Builds what is given to players: build/Koi-Windows.exe, of the version $env:KOI_VERSION. Needs what engine/build.ps1 does, ImageMagick and Inno Setup.
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $true
Set-Location "$PSScriptRoot/.."
$version = if ($env:KOI_VERSION) { $env:KOI_VERSION } else { '0.0.0' }
New-Item -Force -ItemType Directory build/Koi, build/win | Out-Null

$sdk = '1.0.3179.45'
Invoke-WebRequest "https://www.nuget.org/api/v2/package/Microsoft.Web.WebView2/$sdk" -OutFile build/win/webview2.zip
Expand-Archive -Force build/win/webview2.zip build/win/webview2
vcpkg install zlib:x64-windows-static --x-install-root="$PWD/build/win/vcpkg"
magick -background none app/icon.svg -define icon:auto-resize=256,128,64,48,32,16 build/koi.ico
'1 ICON "../koi.ico"' | Set-Content build/win/koi.rc

$vs = & "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe" -latest -property installationPath
& "$vs/Common7/Tools/Launch-VsDevShell.ps1" -Arch amd64 -SkipAutomaticLocation | Out-Null
$zlib = (Get-ChildItem -Recurse build/win/vcpkg/x64-windows-static/lib -Filter *.lib).FullName
rc /nologo /fo build/win/koi.res build/win/koi.rc
cl /nologo /std:c++20 /utf-8 /EHsc /O2 /W3 /MT /D_CRT_SECURE_NO_WARNINGS /Fobuild/win/ /Febuild/Koi/Koi.exe `
  /Ibuild/win/webview2/build/native/include /Ibuild/win/vcpkg/x64-windows-static/include `
  app/main.cpp app/games.cpp app/aes.cpp app/shell_win.cpp build/win/koi.res `
  /link /SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup /MANIFEST:EMBED /MANIFESTINPUT:app/windows/koi.manifest `
  build/win/webview2/build/native/x64/WebView2LoaderStatic.lib $zlib `
  d3d11.lib dcomp.lib dxgi.lib user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib advapi32.lib urlmon.lib winmm.lib version.lib windowsapp.lib
Copy-Item -Recurse -Force app/web, app/covers.txt, app/prepare.py build/Koi/
if ($env:KOI_VERSION) { $env:KOI_VERSION | Set-Content -NoNewline build/Koi/version }
engine/build.ps1 build/Koi/engine
Set-Location "$PSScriptRoot/.."
& "${env:ProgramFiles(x86)}/Inno Setup 6/ISCC.exe" /Qp "/DVersion=$version" app/windows/koi.iss
