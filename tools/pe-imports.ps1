<#
.SYNOPSIS
    Lists the DLL import table of a PE image.

.DESCRIPTION
    Reads a PE32 or PE32+ file and prints every imported module and the
    functions it imports, one "module<TAB>function" line each.

    Ordinal-only imports are printed as "module<TAB>#<ordinal>".

    Used by this project to inventory the Win32 surface that the recompiled
    game needs from its runtime. It reads nothing but the file it is given.

.PARAMETER Exe
    Path to the executable. The unmodified Steam Bayonetta.exe (or its
    untouched backup) is the intended input.

.EXAMPLE
    pwsh -NoProfile -File tools/pe-imports.ps1 -Exe "C:\path\to\Bayonetta.exe"
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [string] $Exe
)

$ErrorActionPreference = 'Stop'

$bytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $Exe))
$peOffset = [BitConverter]::ToInt32($bytes, 0x3C)
if ([BitConverter]::ToUInt32($bytes, $peOffset) -ne 0x00004550) {
    throw "Not a PE file: $Exe"
}

$sectionCount = [BitConverter]::ToUInt16($bytes, $peOffset + 6)
$optionalSize = [BitConverter]::ToUInt16($bytes, $peOffset + 20)
$optional = $peOffset + 24
$sections = $optional + $optionalSize

# DataDirectory[1] is the import table. Its offset differs between PE32 (96)
# and PE32+ (112).
$magic = [BitConverter]::ToUInt16($bytes, $optional)
$dataDir = $optional + $(if ($magic -eq 0x20B) { 112 } else { 96 })
$importRva = [BitConverter]::ToUInt32($bytes, $dataDir + 8)

function Convert-RvaToOffset {
    param([uint32] $Rva)
    for ($i = 0; $i -lt $sectionCount; $i++) {
        $header = $sections + $i * 40
        $virtualSize = [BitConverter]::ToUInt32($bytes, $header + 8)
        $virtualAddress = [BitConverter]::ToUInt32($bytes, $header + 12)
        $rawPointer = [BitConverter]::ToUInt32($bytes, $header + 20)
        if ($Rva -ge $virtualAddress -and $Rva -lt $virtualAddress + $virtualSize) {
            return [int64]$Rva - $virtualAddress + $rawPointer
        }
    }
    throw ("RVA 0x{0:X} is not mapped by any section" -f $Rva)
}

function Read-AsciiZ {
    param([int64] $Offset)
    $end = $Offset
    while ($bytes[$end] -ne 0) { $end++ }
    return [Text.Encoding]::ASCII.GetString($bytes, [int]$Offset, [int]($end - $Offset))
}

$descriptor = Convert-RvaToOffset $importRva
while ($true) {
    $nameRva = [BitConverter]::ToUInt32($bytes, $descriptor + 12)
    if ($nameRva -eq 0) { break }

    $module = Read-AsciiZ (Convert-RvaToOffset $nameRva)
    $thunk = Convert-RvaToOffset ([BitConverter]::ToUInt32($bytes, $descriptor))

    $index = 0
    while ($true) {
        $entry = [BitConverter]::ToUInt32($bytes, $thunk + $index * 4)
        if ($entry -eq 0) { break }

        if (($entry -band 0x80000000) -ne 0) {
            "$module`t#$($entry -band 0xFFFF)"
        }
        else {
            $hintName = Convert-RvaToOffset ([uint32]($entry -band 0x7FFFFFFF))
            "$module`t$(Read-AsciiZ ($hintName + 2))"
        }
        $index++
    }

    $descriptor += 20
}
