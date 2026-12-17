# Build the GameSub audio probe on Windows with the ps5-payload-sdk's win\prospero-clang.cmd.
#
#   powershell -ExecutionPolicy Bypass -File build.ps1
#   powershell -ExecutionPolicy Bypass -File build.ps1 -Send 192.168.1.50
#
# Needs: ps5-payload-sdk (default ..\..\toolchain\ps5-payload-sdk) and LLVM clang for Windows
# (default ..\..\toolchain\llvm\bin, else whatever clang.exe is on PATH).
param(
    [string]$Sdk = "",
    [string]$LlvmBin = "",
    [string]$Send = "",
    [int]$Port = 9021
)
$ErrorActionPreference = "Stop"
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$tc = Join-Path $here "..\..\toolchain"
if (-not $Sdk) { $Sdk = Join-Path $tc "ps5-payload-sdk" }
if (-not $LlvmBin) { $LlvmBin = Join-Path $tc "llvm\bin" }
$Sdk = (Resolve-Path $Sdk).Path
if (Test-Path (Join-Path $LlvmBin "clang.exe")) { $env:PATH = "$((Resolve-Path $LlvmBin).Path);$env:PATH" }
if (-not (Get-Command clang.exe -ErrorAction SilentlyContinue)) { throw "clang.exe not found (LLVM for Windows)" }

$cc = Join-Path $Sdk "win\prospero-clang.cmd"
$srcs = "main.c", "avcap2_probe.c", "sysmon.c", "creds.c", "util.c", "log.c", "notify.c"
$build = Join-Path $here "build\ps5"
$dist = Join-Path $here "dist"
New-Item -ItemType Directory -Force $build, $dist | Out-Null

$objs = @()
foreach ($s in $srcs) {
    $src = Join-Path $here "src\$s"
    $obj = Join-Path $build ($s -replace '\.c$', '.o')
    Write-Host "CC  $s"
    & $cc -std=c11 -Wall -Wextra -O2 "-I$here\src" -c -o $obj $src
    if ($LASTEXITCODE -ne 0) { throw "compile failed: $s" }
    $objs += $obj
}
$elf = Join-Path $dist "gamesub-audio-probe.elf"
Write-Host "LD  $elf"
& $cc -o $elf @objs
if ($LASTEXITCODE -ne 0) { throw "link failed" }

# Same check as check_imports.sh: only imports known to load on 10.20+ firmware.
$readelf = Get-Command llvm-readelf.exe -ErrorAction SilentlyContinue
if ($readelf) {
    $allow = Get-Content (Join-Path $here "imports-allow.txt") | Where-Object { $_ -and -not $_.StartsWith("#") }
    $okNeeded = $allow | Where-Object { $_.StartsWith("needed ") } | ForEach-Object { $_.Substring(7) }
    $okSyms = $allow | Where-Object { -not $_.StartsWith("needed ") }
    $needed = & $readelf.Source -d $elf | Select-String 'Shared library: \[(.*)\]' | ForEach-Object { $_.Matches[0].Groups[1].Value }
    $syms = & $readelf.Source --dyn-syms -W $elf | ForEach-Object {
        $f = ($_ -split '\s+') | Where-Object { $_ }
        if ($f.Count -ge 8 -and $f[6] -eq "UND") { ($f[7] -split '@')[0] }
    } | Sort-Object -Unique
    $badNeeded = $needed | Where-Object { $okNeeded -notcontains $_ }
    $badSyms = $syms | Where-Object { $okSyms -notcontains $_ }
    if ($badNeeded -or $badSyms) {
        Remove-Item $elf
        throw "imports outside the allow-list: $($badNeeded + $badSyms -join ', ')"
    }
    Write-Host "imports ok: $($syms.Count) symbols, NEEDED $($needed -join ' ')"
}
Write-Host "built $elf ($((Get-Item $elf).Length) bytes)"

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
