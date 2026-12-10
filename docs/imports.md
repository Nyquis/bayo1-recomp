# Win32 import inventory

What the game asks the host for, and therefore what `runtime/` must provide.
Measured from an unmodified *Bayonetta* (Steam) executable.

Regenerate with:

```shell
pwsh -NoProfile -File tools/pe-imports.ps1 -Exe <path-to-unmodified-Bayonetta.exe>
```

`docs/imports-full.txt` is that output, 453 imports across 19 modules.

## By module

| Module | Imports | Notes |
|---|---:|---|
| `MSVCR100.dll` | 148 | MSVC 2010 CRT; map onto the host CRT |
| `KERNEL32.dll` | 94 | files, memory, threads, timing |
| `USER32.dll` | 51 | window, message loop, input |
| `MSVCP100.dll` | 38 | C++ runtime, exceptions and iostreams |
| `WS2_32.dll` | 29 | sockets; likely Steam networking, stubbable |
| `d3dx9_43.dll` | 28 | shader compilation, textures, math |
| `WLDAP32.dll` | 16 | pulled in by `ADVAPI32`/Steam, stubbable |
| `ADVAPI32.dll` | 13 | registry, tokens |
| `steam_api.dll` | 11 | init, callbacks, user, pipe |
| `ole32.dll` | 8 | COM plumbing |
| `d3d9.dll` | 3 | `Direct3DCreate9Ex`, `D3DPERF_BeginEvent`, `D3DPERF_EndEvent` |
| `WINMM.dll` | 3 | `timeGetTime`, `timeBeginPeriod`, `timeEndPeriod` |
| `IMM32.dll` | 3 | IME |
| `GDI32.dll` | 2 | font/DC helpers |
| `XINPUT1_3.dll` | 2 | ordinals 2 and 3: `XInputGetState`, `XInputSetState` |
| `DINPUT8.dll` | 1 | `DirectInput8Create` |
| `OLEPRO32.DLL` | 1 | ordinal 251 |
| `SHELL32.dll` | 1 | |
| `CRYPT32.dll` | 1 | |

## The three that decide the architecture

### `d3d9.dll` is one function

`Direct3DCreate9Ex` returns an `IDirect3D9Ex`, which creates an
`IDirect3DDevice9Ex`. Everything else — resources, state, draws, present — goes
through those two COM vtables. So the renderer work is a **vtable
implementation**, not a set of exported functions.

### `D3DXCompileShader` means HLSL at run time

The game ships no precompiled shader blobs it can rely on; it compiles HLSL
through D3DX. The runtime therefore needs a real shader compiler. The cheap
route is to forward to the system's 64-bit `d3dx9_43.dll` (present at
`%WINDIR%\System32\d3dx9_43.dll`, 9.29.952.3111). Translating the resulting
D3D9 bytecode to SPIR-V with `vkd3d-shader` is the Phase 4 route.

### Audio never appears in the import table

No `dsound`, no `waveOut`, no `xaudio2` import. The image contains the strings
`XAudio2_7.DLL` and `CRI NcVoice XAudio2/PCx86 Ver.1.08.00.01`, so the
middleware loads its backend dynamically through the runtime's `LoadLibrary`.
The host's 64-bit `xaudio2_7.dll` (9.29) exists, so this is a marshalling
problem, not a codec problem. Codec work (`ADX`/`AHX`/`HCA`) stays inside the
translated CRI code.

## What this implies for the runtime

1. Win32 layer: `KERNEL32`, `USER32`, `ADVAPI32`, `WINMM`, `IMM32`, `GDI32`,
   `SHELL32`, `OLEPRO32`, `ole32` — thin, mostly direct.
2. CRT layer: `MSVCR100`/`MSVCP100` semantics on the host CRT.
3. Graphics layer: `IDirect3D9Ex` + `IDirect3DDevice9` + the `ID3DX*` objects
   the game actually uses (`ID3DXEffect`, `ID3DXEffectPool`, `ID3DXBuffer`,
   `ID3DXConstantTable`).
4. Input layer: `XInputGetState`/`XInputSetState` and `DirectInput8Create`.
5. Steam layer: stub, with achievements forwarded to RecompLauncher later.
6. Network/security layer: stub `WS2_32`, `WLDAP32`, `CRYPT32`.
