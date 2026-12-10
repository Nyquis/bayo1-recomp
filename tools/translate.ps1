<#
.SYNOPSIS
    Translates work/Bayonetta.exe with xrc and prepares the prototypes header.

.DESCRIPTION
    Two environment flags are part of the build, not preferences:

      XRC_DIRECT_ABI=0   keeps the stack-switching xd_ wrappers out. The
                         direct-ABI build needs four macros from the reference
                         runtime; this one runs bodies directly.
      XRC_RET_VERIFY=1   makes every inlined call check its return address
                         instead of emitting 0 ("no check"), which the shipped
                         xrc.h does not actually treat as "no check". Without
                         it, 35,613 inlined sites fail a check that should be
                         skipped.

    The function map is read from work/tables (game-derived, never committed).

.EXAMPLE
    pwsh -NoProfile -File tools/translate.ps1
#>
[CmdletBinding()]
param(
    [string] $Repo = (Split-Path $PSScriptRoot -Parent)
)

$ErrorActionPreference = 'Stop'

$xrc = Join-Path $Repo 'work\xrc\xrc.exe'
$exe = Join-Path $Repo 'work\Bayonetta.exe'
$gen = Join-Path $Repo 'work\gen'
$tables = Join-Path $Repo 'work\tables'

foreach ($p in @($xrc, $exe, (Join-Path $tables 'function_map.csv'))) {
    if (-not (Test-Path $p)) { throw "Missing $p. See tools/README.md for the toolchain steps." }
}

New-Item -ItemType Directory -Force -Path $gen | Out-Null

$env:XRC_DIRECT_ABI = '0'
$env:XRC_RET_VERIFY = '1'
# xrc looks for overrides/<NAME> relative to the current directory.
Push-Location $Repo
try {
    & $xrc --exe $exe --override Bayonetta --data $tables --all `
        --out $gen --table (Join-Path $gen 'xrc_table.c') `
        --report (Join-Path $Repo 'work\coverage.tsv')
    if ($LASTEXITCODE -ne 0) { throw "xrc failed (exit $LASTEXITCODE)" }
}
finally {
    Remove-Item Env:\XRC_DIRECT_ABI -ErrorAction SilentlyContinue
    Remove-Item Env:\XRC_RET_VERIFY -ErrorAction SilentlyContinue
    Pop-Location
}

$table = Join-Path $gen 'xrc_table.c'
$declarations = Select-String -Path $table -Pattern '^void XRC_CC xf_[0-9a-f]+\(XCtx \*\);$' |
    ForEach-Object { $_.Line }
@(
    '/* Generated from xrc_table.c: forward declarations for cross-page calls. */'
    '#ifndef XRC_PROTOS_H'
    '#define XRC_PROTOS_H'
    '#include "xrc_rt.h"'
) + $declarations + '#endif' | Set-Content -Path (Join-Path $gen 'xrc_protos.h') -Encoding ascii

Write-Host "translated: $($declarations.Count) functions, prototypes written"
