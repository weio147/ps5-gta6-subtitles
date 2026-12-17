# Build the GameSub payload (dist\gamesub.elf) on Windows with ps5-payload-sdk + LLVM.
#
#   powershell -ExecutionPolicy Bypass -File build.ps1
#   powershell -ExecutionPolicy Bypass -File build.ps1 -Send 192.168.1.50
#
# Needs ..\toolchain\ps5-payload-sdk (v0.50) and ..\toolchain\llvm\bin (clang, ld.lld, llvm-readelf).
param(
    [string]$Sdk = "",
    [string]$LlvmBin = "",
    [string]$Send = "",
    [int]$Port = 9021,
    [switch]$Clean
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$tc = Join-Path $here "..\toolchain"
if (-not $Sdk) { $Sdk = Join-Path $tc "ps5-payload-sdk" }
if (-not $LlvmBin) { $LlvmBin = Join-Path $tc "llvm\bin" }
$Sdk = (Resolve-Path $Sdk).Path
if (Test-Path (Join-Path $LlvmBin "clang.exe")) { $env:PATH = "$((Resolve-Path $LlvmBin).Path);$env:PATH" }
if (-not (Get-Command clang.exe -ErrorAction SilentlyContinue)) { throw "clang.exe not found (LLVM for Windows)" }

$cc = Join-Path $Sdk "win\prospero-clang.cmd"
$cxx = Join-Path $Sdk "win\prospero-clang++.cmd"
$build = Join-Path $here "build\ps5"
$dist = Join-Path $here "dist"
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
New-Item -ItemType Directory -Force $build, $dist | Out-Null

$inc = @("-I$here\src\engine", "-I$here\src\common", "-I$here\src\hud", "-I$here\src\ps5", "-I$here\probe\src")
$cSrc = @("probe\src\avcap2_probe.c", "probe\src\sysmon.c", "probe\src\notify.c", "probe\src\creds.c", "probe\src\util.c")
$cxxSrc = @(Get-ChildItem "$here\src\engine\*.cpp", "$here\src\common\*.cpp", "$here\src\hud\*.cpp", "$here\src\ps5\*.cpp" | ForEach-Object { $_.FullName.Substring($here.Length + 1) })

# Rebuild an object when its source or any header in the tree is newer.
$newestHeader = (Get-ChildItem "$here\src", "$here\probe\src" -Recurse -Include *.h, *.hpp | Measure-Object LastWriteTime -Maximum).Maximum
function Build-Object([string]$compiler, [string]$rel, [string[]]$flags) {
    $src = Join-Path $here $rel
    $obj = Join-Path $build (($rel -replace '[\\/]', '_') -replace '\.(c|cpp)$', '.o')
    if ((Test-Path $obj) -and (Get-Item $obj).LastWriteTime -gt (Get-Item $src).LastWriteTime -and (Get-Item $obj).LastWriteTime -gt $newestHeader) {
        return $obj
    }
    Write-Host "CC  $rel"
    & $compiler @flags @inc -c -o $obj $src
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $rel" }
    return $obj
}

$objs = @()
foreach ($s in $cSrc) { $objs += Build-Object $cc $s @("-std=c11", "-Wall", "-Wextra", "-O2") }
foreach ($s in $cxxSrc) { $objs += Build-Object $cxx $s @("-std=c++20", "-Wall", "-Wextra", "-O2", "-DGAMESUB_NO_ZLIB") }

$elf = Join-Path $dist "gamesub.elf"
Write-Host "LD  $elf"
& $cxx -o $elf @objs
if ($LASTEXITCODE -ne 0) { throw "link failed" }

# Imports must be known to exist on the console (a missing one makes the payload exit before main).
$readelf = Get-Command llvm-readelf.exe -ErrorAction SilentlyContinue
if ($readelf) {
    $allow = @()
    foreach ($f in @("probe\imports-allow.txt", "imports-extra.txt")) {
        $p = Join-Path $here $f
        if (Test-Path $p) { $allow += Get-Content $p | ForEach-Object { ($_ -replace '#.*$', '').Trim() } | Where-Object { $_ } }
    }
    $okNeeded = $allow | Where-Object { $_.StartsWith("needed ") } | ForEach-Object { $_.Substring(7) }
    $okSyms = $allow | Where-Object { -not $_.StartsWith("needed ") }
    $needed = & $readelf.Source -d $elf | Select-String 'Shared library: \[(.*)\]' | ForEach-Object { $_.Matches[0].Groups[1].Value }
    $syms = & $readelf.Source --dyn-syms -W $elf | ForEach-Object {
        $f = ($_ -split '\s+') | Where-Object { $_ }
        if ($f.Count -ge 8 -and $f[6] -eq "UND") { ($f[7] -split '@')[0] }
    } | Sort-Object -Unique
    $badNeeded = @($needed | Where-Object { $okNeeded -notcontains $_ })
    $badSyms = @($syms | Where-Object { $okSyms -notcontains $_ })
    if ($badNeeded.Count -or $badSyms.Count) {
        Remove-Item $elf
        $rej = Join-Path $build "imports-rejected.txt"
        ($badNeeded + $badSyms) | Set-Content -Encoding ascii $rej
        throw "$($badNeeded.Count + $badSyms.Count) imports outside the allow-list, listed in $rej"
    }
    Write-Host "imports ok: $($syms.Count) symbols, NEEDED $($needed -join ' ')"
}
Write-Host "built $elf ($([math]::Round((Get-Item $elf).Length / 1KB)) KB)"

if ($Send) {
    Write-Host "sending to ${Send}:$Port"
    $client = New-Object System.Net.Sockets.TcpClient($Send, $Port)
    $stream = $client.GetStream()
    $bytes = [System.IO.File]::ReadAllBytes($elf)
    $stream.Write($bytes, 0, $bytes.Length)
    $stream.Flush()
    $client.Close()
    Write-Host "sent $($bytes.Length) bytes"
}
