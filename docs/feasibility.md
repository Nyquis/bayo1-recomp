# Feasibility

Phase 0 is a gate, not a formality. Nothing here claims the project will
finish; it claims the first two questions have answers.

## Verified (measured on this machine)

| Claim | Method |
|---|---|
| `Bayonetta.exe` is PE32 i386, 4 sections, `Characteristics=0x0103` | PE header parse |
| No SteamStub or packer sections (`.text .rdata .data .rsrc` only) | section table |
| `.text` is 10.07 MB (`0x99A84E`) | section table |
| Not relocatable (`IMAGE_FILE_RELOCS_STRIPPED`) | characteristics |
| 453 imports across 19 modules | import table parse |
| `d3d9.dll` contributes only `Direct3DCreate9Ex` (+ `D3DPERF_*`) | import names |
| `D3DXCompileShader` is imported | import names |
| CRI NcVoice is present and names `XAudio2_7.DLL` | string scan of the image |
| 64-bit `d3d9.dll`, `d3dx9_43.dll`, `xaudio2_7.dll` exist on the host | file/version probe |

Details: [imports.md](imports.md), [imports-full.txt](imports-full.txt).

## Unverified

- **Function count and coverage.** The executable has no symbols. Coverage is
  whatever a Ghidra function map plus XRC's call/jump-table discovery reaches.
  This is the P0 measurement and the gate.
- **Which `IDirect3DDevice9` methods are actually called.** The vtable is
  resolved at run time, so the import table says nothing. It needs a Ghidra
  xref sweep over the `Direct3DCreate9Ex` result, or a run-time vtable log once
  the shim exists.
- **Which `ID3DX*` interfaces are used.** The 28 D3DX imports imply
  `ID3DXEffect`, `ID3DXEffectPool`, `ID3DXBuffer` and `ID3DXConstantTable`, but
  the exact set should be confirmed rather than assumed.
- **Whether any code is generated at run time.** XRC requires that it is not.
  D3DX compiling shaders is data, not code, so it is fine; a JIT would not be.
- **Frame-rate coupling.** The PC build is 60 fps-locked, which is exactly what
  the third-party FPS fix spends its effort on. Native timing fixes are Phase 5
  and are not free just because the code is now 64-bit.

## P0 result (measured 2026-12-10)

Ghidra 12.2, full auto-analysis of the unmodified executable (385 s):

| Measurement | Value |
|---|---|
| Functions exported by Ghidra | 29,737 (599 thunks skipped) |
| Further entry points found by XRC from calls and references | 11,729 |
| **Total functions** | **41,466** |
| Translated | 41,431 (99.9%) |
| Need an override | 35 |
| **Coverage** | **99.92%** |
| Output pages | 154 files, 366.7 MB of C |
| Second run | 0 pages rewritten (incremental) |

The 35, and what happens to them:

| Count | Kind | Handling |
|---:|---|---|
| 31 | MSVC CRT x87 helpers (`x87 args`, `x87 underflow`) | `x87_helper ADDR TAKES GIVES` in `xrc.cfg`, with C implementations beside it |
| 4 | Data read as code (`decode` at `0x0069004e`, `0x0069006b`, `0x00706d63`, `0x00d026f0`) | `unreachable` in `overrides.tsv` once confirmed as data |

The x87 helpers are the same class the reference game folder handles; its
`xrc.cfg` is the template for the format. They are not a coverage failure, they
are the known hand-written layer.

## Toolchain

The translation compiles with any C99 compiler, but *linking* needs a Windows
C runtime and import libraries. The Clang available here
(`witch-time/deps/llvm`, LLVM 23) targets `x86_64-pc-windows-msvc` and ships no
Windows SDK and no MinGW sysroot, so it can compile every page but cannot link
an executable or reach `kernel32`/`d3d9`.

Options, in order of preference:

1. **LLVM-MinGW** (what the reference port and XRC's own examples assume):
   `-target x86_64-w64-mingw32`, full import libraries, static runtime.
2. MSVC Build Tools: `x86_64-pc-windows-msvc` plus the Windows SDK.

The runtime's own headers use GCC inline assembly for `fs:`/`gs:` (TLS), which
MinGW accepts and MSVC does not, so (1) is the intended path.

## P0 pass criteria

1. A Ghidra function map exists for the whole `.text` range.
2. `xrc --report coverage.tsv` reports at least 98% of discovered functions
   translated or explicitly overridden.
3. Every module in the import inventory has a named owner in `runtime/`.
4. No unresolved question remains about where audio output comes from.

If (2) comes back materially below 98%, the options are targeted overrides for
the uncovered functions or a different base executable version — and the
project's shape has to be reconsidered before any runtime work starts.

## Known risks

| Risk | Impact | Mitigation |
|---|---|---|
| D3D9 vtable surface larger than expected | months added to Phase 2 | Forward to the system `d3d9.dll` first; only then replace it |
| Shader bytecode path depends on D3DX internals | Phase 4 blocker | Keep Phase 1–3 on forwarded D3DX; treat SPIR-V translation as its own deliverable |
| 60 fps-coupled game logic | "modern" features stall at Phase 5 | Treat timing as its own phase with its own overrides, like the FPS fix mod did |
| CRI middleware assumptions | audio silence | Codec code is translated, not reimplemented; only the XAudio2 boundary is ours |
