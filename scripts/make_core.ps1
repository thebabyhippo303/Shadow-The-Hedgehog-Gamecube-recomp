# SPDX-License-Identifier: GPL-3.0-only
# Lift and compile one of this port's games (GUPE8P) on Windows x64 with the pinned Nimbus Lifter
# (70c9e2c) and LLVM-MinGW 20261215 into ..\work\<game id>\ppc\native\<game id>.dll.
#
#   powershell -ExecutionPolicy Bypass -File scripts\make_core.ps1 C:\path\to\game.iso
param(
    [Parameter(Mandatory = $true, Position = 0)]
    [string]$Disc
)
$ErrorActionPreference = 'Stop'
$Root = Split-Path -Parent $PSScriptRoot

$Py = $null
if ($env:SHADOW_PYTHON -and (Test-Path $env:SHADOW_PYTHON)) {
    $Py = $env:SHADOW_PYTHON
    $PyArgs = @('-I', '-B')
} elseif (Get-Command py.exe -ErrorAction SilentlyContinue) {
    $Py = (Get-Command py.exe).Source
    $PyArgs = @('-3', '-I', '-B')
} elseif (Get-Command python.exe -ErrorAction SilentlyContinue) {
    $Py = (Get-Command python.exe).Source
    $PyArgs = @('-I', '-B')
} else {
    throw 'make_core: Python 3 (https://www.python.org/downloads/windows/) is required'
}

& $Py @PyArgs (Join-Path $Root 'scripts\make_core.py') $Disc
if ($LASTEXITCODE) { exit $LASTEXITCODE }
