# SPDX-License-Identifier: GPL-3.0-or-later
[CmdletBinding()]
param([string]$OutputRoot = $env:WAVE_PROBE_OUT, [switch]$Audible)
$ErrorActionPreference = 'Stop'
$study = Join-Path $PSScriptRoot '..\..\ps5-veyra-study'
$bash = $env:MSYS_BASH
if (!$bash) { $bash = Join-Path $study 'tools\msys64\usr\bin\bash.exe' }
$sdk = $env:PS5_PAYLOAD_SDK
if (!$sdk) { $sdk = Join-Path $study 'ps5-mvfg\toolchain\ps5-payload-sdk' }
if (!$OutputRoot) { $OutputRoot = Join-Path $study 'scratch-tmp\gtavi-subs-probe' }
if (!(Test-Path -LiteralPath "$sdk\bin\prospero-clang")) { throw 'Set PS5_PAYLOAD_SDK to the SDK root.' }
if (!(Test-Path -LiteralPath $bash)) { throw 'Set MSYS_BASH to the MSYS2 bash executable.' }
$kind = if ($Audible) { 'audible' } else { 'wave' }
& $bash -lc 'exec bash "$(cygpath -u "$1")/build_probe.sh" "$2" "$3" "$4"' wave $PSScriptRoot $sdk $OutputRoot $kind
if ($LASTEXITCODE -ne 0) { throw "Probe build failed ($LASTEXITCODE)." }
