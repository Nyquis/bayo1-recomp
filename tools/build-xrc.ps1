<#
.SYNOPSIS
    Builds xrc.exe from a pinned XRC checkout and a pinned Odin release.

.DESCRIPTION
    XRC needs an Odin compiler whose core:rexcode has XRC's i386 decoder fixes
    (patches/odin-rexcode-i386.patch). Odin releases ship core/ as source, so a
    prebuilt odin.exe plus the patch is enough; Odin itself is not rebuilt.

    Everything is downloaded into the ignored work/ directory. Nothing is
    installed globally.

.PARAMETER Repo
    Repository root. Defaults to the parent of this script's directory.

.PARAMETER OdinVersion
    Odin release tag. The default matches the zip hash below.

.EXAMPLE
    pwsh -NoProfile -File tools/build-xrc.ps1
#>
[CmdletBinding()]
param(
    [string] $Repo = (Split-Path $PSScriptRoot -Parent),
    [string] $OdinVersion = 'dev-2026-12'
)

$ErrorActionPreference = 'Stop'

# Pinned: the release this project built and measured. Changing it means
# re-running the coverage step in docs/feasibility.md.
$odinZip = "odin-windows-amd64-$OdinVersion.zip"
$odinSha256 = 'D2EB99E47200927217E45A7BE8DE807178BF635111FF43041795290FA2DDAEA8'
$odinUrl = "https://github.com/odin-lang/Odin/releases/download/$OdinVersion/$odinZip"

$work = Join-Path $Repo 'work'
$xrc = Join-Path $work 'xrc'
$odin = Join-Path $work 'odin'
$dist = Join-Path $odin 'dist'
$download = Join-Path $work 'odin-dl'

if (-not (Test-Path (Join-Path $xrc 'build.bat'))) {
    throw "No XRC checkout at $xrc. Clone https://github.com/ps4star/XRC there first."
}

New-Item -ItemType Directory -Force -Path $download | Out-Null
$zipPath = Join-Path $download $odinZip

if (-not (Test-Path $zipPath)) {
    Write-Host "Downloading $odinUrl"
    Invoke-WebRequest -Uri $odinUrl -OutFile $zipPath
}

$hash = (Get-FileHash $zipPath -Algorithm SHA256).Hash
if ($hash -ne $odinSha256) {
    throw "Odin zip hash mismatch: expected $odinSha256, got $hash"
}

if (-not (Test-Path (Join-Path $dist 'odin.exe'))) {
    Expand-Archive -Path $zipPath -DestinationPath $odin -Force
}

# XRC's patch touches core/rexcode only, i.e. core library source, not the
# compiler. Idempotent: skip if the decoder already carries the fix.
$decoder = Join-Path $dist 'core\rexcode\isa\x86\decoder.odin'
if (-not (Select-String -Path $decoder -Pattern 'exclude sized rows' -Quiet)) {
    # work/odin/dist lives inside this git repository, so git resolves patch
    # paths against the repository root. --directory re-roots them, otherwise
    # git silently reports "Skipped patch" for every file.
    $relative = (Resolve-Path -Relative (Join-Path $dist 'core')).TrimStart('.\/')
    $relative = $relative -replace '\\', '/'
    Push-Location $Repo
    try {
        git apply --directory=$relative -p1 (Join-Path $xrc 'patches\odin-rexcode-i386.patch')
    }
    finally {
        Pop-Location
    }
}

$env:ODIN = Join-Path $dist 'odin.exe'
Push-Location $xrc
try {
    & $env:ODIN build src -out:xrc.exe -o:speed -extra-linker-flags:/STACK:16777216
    if ($LASTEXITCODE -ne 0) { throw "xrc build failed (exit $LASTEXITCODE)" }
}
finally {
    Pop-Location
}

$exe = Join-Path $xrc 'xrc.exe'
Write-Host ("xrc.exe built: {0:N0} bytes, sha256 {1}" -f (Get-Item $exe).Length,
    (Get-FileHash $exe -Algorithm SHA256).Hash)
