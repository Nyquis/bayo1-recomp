# Generates the D3D9 vtable argument table from the toolchain's d3d9.h.
#
# The guest is a 32-bit PE and the host is 64-bit, but D3D9's own structs are
# byte-identical on both sides (no host pointers inside them) and guest memory
# is mapped at a fixed host address, so a guest pointer is a valid host pointer.
# That means nearly every method can simply be forwarded: the only thing the
# runtime needs to know per slot is how many stack arguments to pop and whether
# the boundary actually differs.
#
# d3d9.h declares it: STDMETHOD(Name)(THIS_ a, b) PURE; - THIS_ is parameter 1,
# stack-passed, __stdcall, callee pops. The table below is derived from that and
# nothing here is guessed.
#
# A method is marked manual when forwarding it would be wrong:
#   IDirect3D*  - an interface parameter or result: the guest pointer has to be
#                 translated, and a returned interface wrapped
#   HWND        - 4 bytes in the guest, 8 on the host
#   D3DPRESENT_PARAMETERS - carries an HWND
#   float/double - passed in a different register class on x64
[CmdletBinding()]
param(
    [string] $Header,
    [string] $Out
)

$ErrorActionPreference = 'Stop'
if (-not $Header) {
    $mm = Join-Path (Split-Path $PSScriptRoot -Parent) 'work\llvm-mingw\llvm-mingw-20261202-ucrt-x86_64'
    $Header = Join-Path $mm 'include\d3d9.h'
}
if (-not $Out) { $Out = Join-Path (Split-Path $PSScriptRoot -Parent) 'work\gen\d3d9_slots.h' }
if (-not (Test-Path $Header)) { throw "Missing $Header" }

$lines = Get-Content -LiteralPath $Header

function Get-Slots([string]$iface) {
    $start = ($lines | Select-String -Pattern "^\s*DECLARE_INTERFACE_(?:IID_)?\($iface," | Select-Object -First 1).LineNumber
    if (-not $start) { throw "no DECLARE_INTERFACE for $iface" }
    # the interface body ends at the first line that is just "};"
    $end = $start
    for ($i = $start; $i -lt $lines.Count; $i++) {
        if ($lines[$i] -match '^\s*\};\s*$') { $end = $i; break }
    }
    # declarations wrap across lines, so scan the whole body as one string
    $text = (($lines[($start - 1)..$end] -join ' ') -replace '\s+', ' ')
    $slots = @()
    $pos = 0
    # both forms appear: STDMETHOD(Name)(...) and STDMETHOD_(Return, Name)(...)
    $re = [regex]'STDMETHOD_?\s*\(\s*(?:[A-Za-z_][\w\s\*]*\s*,\s*)?([A-Za-z_]\w*)\s*\)\s*\('
    $m = $re.Match($text)
    while ($m.Success) {
        $name = $m.Groups[1].Value
        $popen = $m.Index + $m.Length - 1
        $depth = 1; $wend = -1
        for ($c = $popen + 1; $c -lt $text.Length; $c++) {
            if ($text[$c] -eq '(') { $depth++ }
            elseif ($text[$c] -eq ')') { $depth--; if ($depth -eq 0) { $wend = $c; break } }
        }
        if ($wend -lt 0) { throw "unbalanced parameters for $iface::$name" }
        $params = $text.Substring($popen + 1, $wend - $popen - 1)
        $params = $params -replace '^\s*THIS_\s*,?', '' -replace '^\s*THIS\s*,?', ''
        $params = $params.Trim().Trim(',')

        $count = 0
        if ($params.Length -gt 0) {
            $count = 1; $depth = 0
            foreach ($ch in $params.ToCharArray()) {
                if ($ch -eq '(' -or $ch -eq '[') { $depth++ }
                elseif ($ch -eq ')' -or $ch -eq ']') { $depth-- }
                elseif ($ch -eq ',' -and $depth -eq 0) { $count++ }
            }
        }

        # per-parameter classification: which arguments are an interface the
        # runtime must translate to its host pointer, and which slots cannot be
        # forwarded at all (HWND/float in the wrong register class, or an
        # interface handed *back* through a pointer-to-pointer).
        $inMask = 0
        $hard = $false
        $hardMask = 0
        $ptrMask = 0
        if ($count -gt 0) {
            $parts = @(); $depth = 0; $cur = ''
            foreach ($ch in $params.ToCharArray()) {
                if ($ch -eq '(' -or $ch -eq '[') { $depth++ }
                elseif ($ch -eq ')' -or $ch -eq ']') { $depth-- }
                if ($ch -eq ',' -and $depth -eq 0) { $parts += $cur; $cur = '' } else { $cur += $ch }
            }
            $parts += $cur
            for ($k = 0; $k -lt $parts.Count; $k++) {
                $p = $parts[$k]
                if ($p -match 'IDirect3D') {
                    if ($p -match '\*\*') { $hard = $true; $hardMask = $hardMask -bor (1 -shl $k) }
                    else { $inMask = $inMask -bor (1 -shl $k) }
                }
                # a bare float/double cannot be forwarded (different register
                # class on x64), but a pointer to one is just a guest pointer
                if ($p -match 'HWND|D3DPRESENT_PARAMETERS|HMONITOR') {
                    $hard = $true; $hardMask = $hardMask -bor (1 -shl $k)
                }
                elseif (($p -notmatch '\*') -and ($p -match 'float|double|FLOAT')) {
                    $hard = $true; $hardMask = $hardMask -bor (1 -shl $k)
                }
                # a pointer that is no interface is a guest pointer: host code must
                # see it rebased into guest memory, which does not live at address 0
                if (($p -match '\*') -and ($p -notmatch 'IDirect3D')) {
                    $ptrMask = $ptrMask -bor (1 -shl $k)
                }
            }
        }
        $slots += [pscustomobject]@{ Name = $name; Args = $count; Manual = $hard; InMask = $inMask; PtrMask = $ptrMask }
        $m = $re.Match($text, $wend)
    }
    return $slots
}

$d3d9 = Get-Slots 'IDirect3D9Ex'
$dev = Get-Slots 'IDirect3DDevice9Ex'

# Every interface the guest can hold a guest object for. The generator only
# needs the declaration name; slot order, argument counts and the marshalling
# question are all in the header.
$ifaces = @(
    @{ C = 'IDirect3DVertexDeclaration9'; P = 'vdecl' },
    @{ C = 'IDirect3DTexture9';           P = 'tex' },
    @{ C = 'IDirect3DCubeTexture9';       P = 'cube' },
    @{ C = 'IDirect3DVolumeTexture9';     P = 'voltex' },
    @{ C = 'IDirect3DVolume9';            P = 'vol' },
    @{ C = 'IDirect3DSurface9';           P = 'surf' },
    @{ C = 'IDirect3DVertexBuffer9';      P = 'vb' },
    @{ C = 'IDirect3DIndexBuffer9';       P = 'ib' },
    @{ C = 'IDirect3DVertexShader9';      P = 'vs' },
    @{ C = 'IDirect3DPixelShader9';       P = 'ps' },
    @{ C = 'IDirect3DStateBlock9';        P = 'sb' },
    @{ C = 'IDirect3DSwapChain9';         P = 'swap' }
)

$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine('/* Generated by tools/gen-d3d-slots.ps1 from d3d9.h. Do not edit. */')
[void]$sb.AppendLine('/* Slots are in declaration order; args excludes `this`, which is arg 0. */')
foreach ($t in @(@{N='d3d9'; S=$d3d9}, @{N='dev'; S=$dev}, @{N='query'; S=(Get-Slots 'IDirect3DQuery9')})) {
    $n = $t.S.Count
    [void]$sb.AppendLine("#define $(($t.N).ToUpper())_SLOT_COUNT $n")
    $args = ($t.S | ForEach-Object { $_.Args }) -join ', '
    $man = ($t.S | ForEach-Object { if ($_.Manual) { 1 } else { 0 } }) -join ', '
    [void]$sb.AppendLine("static const unsigned char $($t.N)_args[$n] = { $args };")
    [void]$sb.AppendLine("static const unsigned char $($t.N)_manual[$n] = { $man };")
    $inm = ($t.S | ForEach-Object { $_.InMask }) -join ", "
    [void]$sb.AppendLine("static const unsigned short $($t.N)_in[$n] = { $inm };")
    $ptrm = ($t.S | ForEach-Object { $_.PtrMask }) -join ", "
    [void]$sb.AppendLine("static const unsigned short $($t.N)_ptr[$n] = { $ptrm };")
    [void]$sb.AppendLine("/* names, for the slots the runtime still reports */")
    [void]$sb.AppendLine("static const char *const $($t.N)_names[$n] = {")
    foreach ($s in $t.S) { [void]$sb.AppendLine("    `"$($s.Name)`",") }
    [void]$sb.AppendLine('};')
    [void]$sb.AppendLine('')
}

# the resource interfaces, one block each, plus the table the runtime walks
[void]$sb.AppendLine('/* ---- resource interfaces ---- */')
$entries = @()
foreach ($f in $ifaces) {
    $slots = @()
    try { $slots = @(Get-Slots $f.C) } catch { Write-Warning "$($f.C): $($_.Exception.Message)"; continue }
    if ($slots.Count -eq 0) { Write-Warning "$($f.C): no slots"; continue }
    $n = $slots.Count
    $p = $f.P
    [void]$sb.AppendLine("#define $(($p).ToUpper())_SLOT_COUNT $n")
    [void]$sb.AppendLine("static const unsigned char $($p)_args[$n] = { $(($slots | ForEach-Object { $_.Args }) -join ', ') };")
    [void]$sb.AppendLine("static const unsigned char $($p)_manual[$n] = { $(($slots | ForEach-Object { if ($_.Manual) { 1 } else { 0 } }) -join ', ') };")
    [void]$sb.AppendLine("static const unsigned short $($p)_in[$n] = { $(($slots | ForEach-Object { $_.InMask }) -join ", ") };")
    [void]$sb.AppendLine("static const unsigned short $($p)_ptr[$n] = { $(($slots | ForEach-Object { $_.PtrMask }) -join ", ") };")
    [void]$sb.AppendLine("static const char *const $($p)_names[$n] = { $(($slots | ForEach-Object { '"' + $_.Name + '"' }) -join ', ') };")
    [void]$sb.AppendLine('')
    $entries += "$($p)_args, $($p)_manual, $($p)_in, $($p)_ptr, $($p)_names, $n, `"$($f.C)`""
}
[void]$sb.AppendLine('static const struct { const unsigned char *args, *manual; const unsigned short *in, *ptr; const char *const *names; unsigned count; const char *iface; } d3d_res[] = {')
foreach ($e in $entries) { [void]$sb.AppendLine("    { $e },") }
[void]$sb.AppendLine('};')
[void]$sb.AppendLine('#define D3D_RES_COUNT (sizeof d3d_res / sizeof d3d_res[0])')

New-Item -ItemType Directory -Force -Path (Split-Path $Out -Parent) | Out-Null
Set-Content -LiteralPath $Out -Value $sb.ToString() -Encoding ascii
Write-Host "wrote ${Out}: IDirect3D9Ex $($d3d9.Count) slots, IDirect3DDevice9Ex $($dev.Count), $($entries.Count) resource interfaces"