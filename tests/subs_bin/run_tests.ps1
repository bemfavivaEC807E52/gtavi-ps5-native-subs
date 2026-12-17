# SPDX-License-Identifier: GPL-3.0-or-later
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $DataDir,
    [string] $Capture,
    [string] $Lz4Dir = $env:LZ4_DIR,
    [string] $ClangDir = $env:CLANG_DIR,
    [switch] $Hant
)
$ErrorActionPreference = 'Stop'
$study = Join-Path $PSScriptRoot '..\..\..\ps5-veyra-study'
if (!$Lz4Dir) { $Lz4Dir = Join-Path $study 'mvexport' }
if (!$ClangDir) { $ClangDir = Join-Path $study 'tools\msys64\clang64\bin' }
$data = (Resolve-Path -LiteralPath $DataDir).Path
$work = Join-Path $data ('host-' + [Guid]::NewGuid().ToString('N').Substring(0,8))
New-Item -ItemType Directory -Path $work | Out-Null
$original = $env:PATH, $env:TEMP, $env:TMP
try {
    $env:PATH = "$ClangDir;$env:PATH"
    $env:TEMP = $work
    $env:TMP = $work
    $images = @()
    $variants = @('subs')
    if ($Hant) { $variants += 'subs.hant' }
    foreach ($name in $variants) {
        $raw = Join-Path $data "$name.raw.bin"
        $compressed = Join-Path $data "$name.bin"
        $options = @()
        if ($Capture) { $options += @('--capture', $Capture) }
        if ($name -eq 'subs.hant') { $options += '--hant' }
        & python -B "$PSScriptRoot\test_subs_bin.py" $raw $compressed @options
        if ($LASTEXITCODE) { throw "Python checks failed for $name" }
        $images += $raw, $compressed
    }
    & clang -std=c11 -O2 -c "$Lz4Dir\lz4.c" -o "$work\lz4.o"
    if ($LASTEXITCODE) { throw 'Cannot compile liblz4' }
    foreach ($mode in @('c','cpp')) {
        $exe = Join-Path $work "test-$mode.exe"
        $flags = @('-O2', '-Wall', '-Wextra', '-Werror', '-I', $Lz4Dir)
        if ($mode -eq 'c') {
            & clang -std=c11 @flags -x c "$PSScriptRoot\test_subs_bin.cpp" -x none "$work\lz4.o" -o $exe
        } else {
            & clang++ -std=c++20 @flags "$PSScriptRoot\test_subs_bin.cpp" "$work\lz4.o" -o $exe
        }
        if ($LASTEXITCODE) { throw "Compile failed for $mode" }
        & $exe @images
        if ($LASTEXITCODE) { throw "Native checks failed for $mode" }
    }
    Write-Output "Host test directory $work"
} finally {
    $env:PATH, $env:TEMP, $env:TMP = $original
}
