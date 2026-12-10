<#
.SYNOPSIS
    Compiles XRC's generated pages and the dispatch table into objects.

.DESCRIPTION
    Reads work/gen (written by xrc) and work/xrc/include (xrc.h), and writes
    work/obj/*.o. It does not link: linking needs a Windows C runtime and
    import libraries that this toolchain does not ship yet (see
    docs/feasibility.md, "Toolchain").

.PARAMETER Clang
    clang.exe to use. Defaults to LLVM's clang on PATH.

.PARAMETER Jobs
    Parallel compilations. Default 8.

.EXAMPLE
    pwsh -NoProfile -File tools/build-game.ps1
#>
[CmdletBinding()]
param(
    [string] $Repo = (Split-Path $PSScriptRoot -Parent),
    [string] $Clang = 'clang',
    [int] $Jobs = 8
)

$ErrorActionPreference = 'Stop'

$gen = Join-Path $Repo 'work\gen'
$obj = Join-Path $Repo 'work\obj'
$include = Join-Path $Repo 'work\xrc\include'
$runtime = Join-Path $Repo 'runtime'
$table = Join-Path $gen 'xrc_table.c'

if (-not (Test-Path $table)) {
    throw "No translation in $gen. Run xrc first (see tools/README.md)."
}

New-Item -ItemType Directory -Force -Path $obj | Out-Null

# Cross-page calls are direct C calls (XCALLD), so every page needs every
# prototype. The table already declares each translated function; reuse those
# lines instead of asking xrc for a second format.
$protos = Join-Path $gen 'xrc_protos.h'
$declarations = Select-String -Path $table -Pattern '^void XRC_CC xf_[0-9a-f]+\(XCtx \*\);$' |
    ForEach-Object { $_.Line }
@(
    '/* Generated from xrc_table.c: forward declarations for cross-page calls. */'
    '#ifndef XRC_PROTOS_H'
    '#define XRC_PROTOS_H'
    '#include "xrc_rt.h"'
) + $declarations + '#endif' | Set-Content -Path $protos -Encoding ascii

$pages = Get-ChildItem $gen -Filter 'page_*.c'
Write-Host "Compiling $($pages.Count) pages with $Jobs jobs"

$started = Get-Date
$failures = $pages | ForEach-Object -Parallel {
    $out = Join-Path $using:obj ($_.BaseName + '.o')
    $log = & $using:Clang -c $_.FullName `
        -I $using:include -I $using:runtime -include $using:protos `
        -O1 -fno-strict-aliasing -w -o $out 2>&1
    if ($LASTEXITCODE -ne 0) {
        [pscustomobject]@{ Page = $_.Name; Error = ($log | Select-Object -First 3) -join ' / ' }
    }
} -ThrottleLimit $Jobs

$elapsed = [int]((Get-Date) - $started).TotalSeconds
if ($failures) {
    $failures | Format-Table -AutoSize -Wrap
    throw "$(@($failures).Count) page(s) failed to compile"
}

$objects = Get-ChildItem $obj -Filter 'page_*.o'
Write-Host ("{0} pages compiled in {1}s, {2:N1} MB" -f $objects.Count, $elapsed,
    (($objects | Measure-Object Length -Sum).Sum / 1MB))
