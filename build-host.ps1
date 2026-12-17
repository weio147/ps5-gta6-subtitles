# PC test build of the payload (dist\gamesub-host.exe): same engine and main loop, run on a WAV.
#
#   powershell -ExecutionPolicy Bypass -File build-host.ps1
#   dist\gamesub-host.exe <root>     # <root>\gamesub.ini (audio_source=replay, replay_wav=...),
#                                    # <root>\packs\<kind>\..., log in <root>\gamesub.log
#
# Needs ..\toolchain\llvm-mingw (github.com/mstorsjo/llvm-mingw, ucrt x86_64).
param([string]$Mingw = "", [switch]$Clean)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
if (-not $Mingw) { $Mingw = Join-Path $here "..\toolchain\llvm-mingw" }
$cxx = Join-Path (Resolve-Path $Mingw).Path "bin\x86_64-w64-mingw32-clang++.exe"
$build = Join-Path $here "build\host"
$dist = Join-Path $here "dist"
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
New-Item -ItemType Directory -Force $build, $dist | Out-Null

$inc = @("-I$here\src\engine", "-I$here\src\common", "-I$here\src\hud", "-I$here\src\ps5", "-I$here\probe\src")
$flags = @("-std=c++20", "-O2", "-Wall", "-Wextra", "-DGAMESUB_NO_ZLIB", "-DGAMESUB_HOST")
$srcs = @(Get-ChildItem "$here\src\engine\*.cpp", "$here\src\common\*.cpp", "$here\src\hud\*.cpp", "$here\src\ps5\main.cpp", "$here\src\ps5\overlay.cpp", "$here\src\host\*.cpp" | ForEach-Object FullName)
# hud_demo.cpp is its own program (dist\hud-demo.exe: the HUD from a scripted timeline, PNG frames)
$newestHeader = (Get-ChildItem "$here\src", "$here\probe\src" -Recurse -Include *.h, *.hpp | Measure-Object LastWriteTime -Maximum).Maximum
$objs = @()
foreach ($src in $srcs) {
    $rel = $src.Substring($here.Length + 1)
    $obj = Join-Path $build (($rel -replace '[\\/]', '_') -replace '\.cpp$', '.o')
    $objs += $obj
    if ((Test-Path $obj) -and (Get-Item $obj).LastWriteTime -gt (Get-Item $src).LastWriteTime -and (Get-Item $obj).LastWriteTime -gt $newestHeader) { continue }
    Write-Host "CC  $rel"
    & $cxx @flags @inc -c -o $obj $src
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $rel" }
}
$demoObj = $objs | Where-Object { $_ -like "*hud_demo.o" }
$mainObj = $objs | Where-Object { $_ -like "*ps5_main.o" }
$exe = Join-Path $dist "gamesub-host.exe"
Write-Host "LD  $exe"
& $cxx -static -o $exe @($objs | Where-Object { $_ -ne $demoObj }) -lpsapi
if ($LASTEXITCODE -ne 0) { throw "link failed" }
$demo = Join-Path $dist "hud-demo.exe"
Write-Host "LD  $demo"
& $cxx -static -o $demo @($objs | Where-Object { $_ -ne $mainObj }) -lpsapi
if ($LASTEXITCODE -ne 0) { throw "link failed (demo)" }
Write-Host "built $exe, $demo"
