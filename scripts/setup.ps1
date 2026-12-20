# SPDX-License-Identifier: GPL-3.0-only
# One-time setup on Windows x64: download the pinned LLVM-MinGW compiler and build the host with it (unless bin\kami-gc.exe
# is already included in a Windows package), download the Eye of Providence Windows release (unless already included), and,
# when given a disc, stage it and lift its core with the pinned Nimbus Lifter (70c9e2c). Every download is checked against
# its pinned SHA-256. Nothing game-derived is written into this repository; everything goes to ..\work.
#
#   powershell -ExecutionPolicy Bypass -File scripts\setup.ps1 [C:\path\to\game.iso]
param(
    [Parameter(Position = 0)]
    [string]$Disc = ''
)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # (the progress bar slows downloads down a lot)
$Root = Split-Path -Parent $PSScriptRoot
$Work = if ($env:SHADOW_WORK) { $env:SHADOW_WORK } else { Join-Path (Split-Path -Parent $Root) 'work' }
$env:SHADOW_WORK = $Work
New-Item -ItemType Directory -Force $Work | Out-Null

$LlvmMingw = 'llvm-mingw-20261215-ucrt-x86_64'
$LlvmMingwSha256 = '3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797'
$EopVersion = '0.1.7'
$EopZip = "eye-of-providence-$EopVersion-windows-x86_64"
$EopZipSha256 = '81a0f6bbeaec8e59b46475b4b3897d7bcba9974f2e07256de2ec904d61273c22'

function Get-Checked($Url, $File, $Sha256) {
    if (-not (Test-Path $File)) {
        Write-Host "setup: downloading $Url"
        Invoke-WebRequest -UseBasicParsing -Uri $Url -OutFile "$File.part"
        Move-Item -Force "$File.part" $File
    }
    $got = (Get-FileHash -Algorithm SHA256 $File).Hash.ToLower()
    if ($got -ne $Sha256) { Remove-Item -Force $File; throw "setup: $File does not match its pinned SHA-256" }
}

function Find-Python {
    if ($env:SHADOW_PYTHON -and (Test-Path $env:SHADOW_PYTHON)) {
        return @{ Exe = $env:SHADOW_PYTHON; Args = @('-I', '-B') }
    }
    if (Get-Command py.exe -ErrorAction SilentlyContinue) {
        return @{ Exe = (Get-Command py.exe).Source; Args = @('-3', '-I', '-B') }
    }
    if (Get-Command python.exe -ErrorAction SilentlyContinue) {
        return @{ Exe = (Get-Command python.exe).Source; Args = @('-I', '-B') }
    }
    return $null
}

Write-Host '== Python (the launcher)'
$PyInfo = Find-Python
$pyw = Get-Command pyw.exe, pythonw.exe -ErrorAction SilentlyContinue | Select-Object -First 1
if (-not $pyw -and -not $PyInfo) { Write-Warning 'setup: Python 3 (python.org, with tcl/tk) is needed for the launcher window' }

$IncludedHost = Join-Path $Root 'bin\kami-gc.exe'
if ((Test-Path $IncludedHost) -and -not $env:SHADOW_REBUILD_HOST) {
    Write-Host "== host (included: $IncludedHost)"
} else {
    Write-Host '== compiler (LLVM-MinGW 20261215)'
    $Tools = Join-Path $Work 'tools'
    New-Item -ItemType Directory -Force $Tools | Out-Null
    $Cc = Join-Path $Tools "$LlvmMingw\bin\clang.exe"
    if (-not (Test-Path $Cc)) {
        $zip = Join-Path $Tools "$LlvmMingw.zip"
        Get-Checked "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/$LlvmMingw.zip" $zip $LlvmMingwSha256
        Expand-Archive -Force $zip $Tools
        Remove-Item -Force $zip
    }
    $Cxx = Join-Path $Tools "$LlvmMingw\bin\clang++.exe"

    if (-not $PyInfo) { throw 'setup: Python 3 (python.org) is required to resolve Kami-No-Shinden' }
    Write-Host '== Kami-No-Shinden host'
    $Kami = (& $PyInfo.Exe @($PyInfo.Args) (Join-Path $Root 'scripts\kami.py') --work $Work | Select-Object -Last 1).Trim()
    if ($LASTEXITCODE -or -not $Kami) { throw 'setup: resolving Kami-No-Shinden failed' }
    $Build = Join-Path $Root 'build'
    $Obj = Join-Path $Build 'obj'
    New-Item -ItemType Directory -Force $Obj | Out-Null
    $hashi = Join-Path $Kami 'third_party\hashi\components'
    $inc = @('-I', (Join-Path $Kami 'src'), '-I', "$hashi\gc-dev\include", '-I', "$hashi\gc-cheats\include")
    $objs = @()
    foreach ($c in @("$hashi\gc-dev\src\gc_dev.c", "$hashi\gc-cheats\src\gc_cheats.c")) {
        $o = Join-Path $Obj ([IO.Path]::GetFileNameWithoutExtension($c) + '.o')
        & $Cc -std=c11 -O2 -DNDEBUG @inc -c $c -o $o
        if ($LASTEXITCODE) { throw "setup: compiling $c failed" }
        $objs += $o
    }
    foreach ($s in @('gc_ax', 'gc_host', 'gc_disc', 'gc_lan')) {
        $o = Join-Path $Obj "$s.o"
        & $Cxx -std=c++17 -O3 -DNDEBUG @inc -c (Join-Path $Kami "src\$s.cpp") -o $o
        if ($LASTEXITCODE) { throw "setup: compiling src\$s.cpp failed" }
        $objs += $o
    }
    & $Cxx -static -o (Join-Path $Build 'kami-gc.exe') @objs -lws2_32
    if ($LASTEXITCODE) { throw 'setup: linking the host failed' }
    Write-Host "setup: built $(Join-Path $Build 'kami-gc.exe')"
}

Write-Host "== Eye of Providence $EopVersion (renderer)"
$IncludedEop = Join-Path $Root "$EopZip\bin\libsagas_live_graphics.dll"
$Eop = Join-Path $Work $EopZip
if (Test-Path $IncludedEop) {
    Write-Host "setup: using included Eye of Providence $EopVersion"
} elseif (-not (Test-Path (Join-Path $Eop 'bin\libsagas_live_graphics.dll'))) {
    $zip = Join-Path $Work "$EopZip.zip"
    Get-Checked "https://github.com/thebabyhippo303/eye-of-providence/releases/download/v$EopVersion/$EopZip.zip" $zip $EopZipSha256
    Expand-Archive -Force $zip $Work
    Remove-Item -Force $zip
}

if ($Disc) {
    if (-not $PyInfo) { throw 'setup: Python 3 (python.org) is required to import and lift a disc' }
    $PyExe = $PyInfo.Exe
    $PyArgs = $PyInfo.Args
    Write-Host '== disc'
    $Staged = (& $PyExe @PyArgs (Join-Path $Root 'scripts\shadowdisc.py') import $Disc | Select-Object -Last 1).Trim()
    if ($LASTEXITCODE -or -not $Staged) { throw 'setup: disc import failed' }
    $Info = (& $PyExe @PyArgs (Join-Path $Root 'scripts\shadowdisc.py') info $Staged | Select-Object -Last 1).Trim()
    if ($LASTEXITCODE -or -not $Info) { throw 'setup: disc check failed' }
    $Game = ($Info -split ' ')[0]
    $Gw = Join-Path $Work $Game
    Write-Host "== core ($Game)"
    $Supplied = Get-ChildItem (Join-Path $Gw 'core') -Filter *.dll -ErrorAction SilentlyContinue
    $Lifted = Get-ChildItem (Join-Path $Gw 'ppc\native') -Filter *.dll -ErrorAction SilentlyContinue
    if ($Supplied) {
        Write-Host "setup: using the core you supplied in $(Join-Path $Gw 'core')"
    } elseif ($Lifted) {
        $ResFile = Join-Path $Gw 'ppc\result.json'
        $Meta = if (Test-Path $ResFile) { Get-Content $ResFile -Raw | ConvertFrom-Json } else { $null }
        $Opt = $Meta.optimization
        if (-not $Meta.core_build_ids.main -or $Meta.fastmem -or ($Opt -notin @('O2', 'O3')) -or ($env:SHADOW_OPT -and $Opt -ne $env:SHADOW_OPT)) {
            Write-Host "setup: rebuilding $Game with checked memory from cached source"
            & $PyExe @PyArgs (Join-Path $Root 'scripts\make_core.py') $Staged
            if ($LASTEXITCODE) { throw "setup: rebuilding $Game failed" }
        } else {
            Write-Host "setup: core already lifted in $Gw (-$Opt)"
        }
    } elseif (Test-Path (Join-Path $Root "lift\$Game\lift-profile.json")) {
        Write-Host '== lift (Nimbus Lifter 70c9e2c, pinned)'
        & $PyExe @PyArgs (Join-Path $Root 'scripts\make_core.py') $Staged
        if ($LASTEXITCODE) { throw "setup: lifting $Game failed" }
    } else {
        Write-Host "setup: $Game has no lift profile yet; put its Windows core (.dll) in $(Join-Path $Gw 'core')"
    }
    Write-Host 'setup: done. Play from the launcher (PLAY.cmd or scripts\launcher.cmd).'
} else {
    foreach ($g in @('GUPE8P')) {
        $core = Join-Path $Work "$g\core"
        $lifted = Join-Path $Work "$g\ppc\native"
        New-Item -ItemType Directory -Force $core | Out-Null
        $hasSupplied = Get-ChildItem $core -Filter *.dll -ErrorAction SilentlyContinue
        $hasLifted = Get-ChildItem $lifted -Filter *.dll -ErrorAction SilentlyContinue
        if (-not $hasSupplied -and -not $hasLifted) {
            Write-Host "setup: $g has no core yet: choose its disc and click Set up in the launcher (or put its .dll in $core)"
        }
    }
    Write-Host 'setup: done. Start scripts\launcher.cmd, choose the game and its disc, click Set up (or supply a core), then PLAY.'
}
