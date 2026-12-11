# State

Where the project actually is, so a new session does not have to read a
transcript. Update this file at the end of every working session.

## Status

Phase 1 (boot). The translated game runs from its entry point through CRT
initialisation and into its own C++ code, then stops on an unconstructed
static object.

```
runtime: 453 imports bound, entry 00d78239
runtime: a call to 00000000: no function there (return 00c6eafa)
  object 05a57944 vtable 00000000: 00000000 ...
```

## What works

- Translation: 41,466 functions, 99.92% (35 need overrides).
- Build: pages compile in ~56 s on 8 jobs; xrc regenerates in ~25 s.
- Runtime: `runtime/rt.c`, 118 of 453 imports.
  - guest memory at `0x7FFF0000`, PE sections mapped, all IAT slots bound and
    named, guest TEB (`fs:`) with SEH head, stack bounds and TLS array.
  - dispatcher over `xrc_fns`, import lookup by `dll!name`, `_initterm` with
    guest callbacks, a bump allocator, guest TLS, printf family, secure CRT.
- Failure reporting: an unimplemented import prints its name; an undefined
  call prints the return address and, if `esi` points at one, the object and
  its vtable.

## The current blocker

The game now reaches its renderer setup. Current stop:

```
object 05a57944 initialised by initialiser at 00d7c740
runtime: import not implemented: MSVCP100.dll!??0?$basic_ios@D@...
```

That is `std::basic_ios<char>::basic_ios(void)` — the game has passed window
creation, COM initialisation, Steam, D3DPERF markers and the C time functions,
and is now constructing its C++ iostream logging layer. After this comes
`Direct3DCreate9Ex`.

Steam is deliberately **offline**: `SteamAPI_Init` returns 0. Returning success
while providing no interfaces made the game dereference a null singleton; with
no Steam it takes its offline path and continues.

Next:

1. **MSVCP100 iostreams** (38 imports): `basic_ios`, `basic_streambuf`,
   `basic_ostream::operator<<` for int/unsigned/short/uint64, `endl`, `setw`,
   `clear`, `setstate`. This is MSVC 2010's ABI, so it needs a small shim with
   the real layout, not a stub: the operators return `*this` and the objects
   are constructed by the game.
2. Then `d3d9.dll!Direct3DCreate9Ex`, marshalled onto DXVK.
3. Two "falls through" trampolines remain; one bogus Ghidra function
   (`0x00414302`, no callers or jumps) was removed from the map to get past a
   return-address check. The exporter should learn to spot these instead.
4. `GetProcAddress` / `LoadLibraryA` still return 0 — keep both in mind.

## Commands

```shell
pwsh -NoProfile -File tools/translate.ps1     # xrc -> work/gen, ~25 s
pwsh -NoProfile -File tools/build-game.ps1    # pages -> work/obj2, ~56 s
# link (mingw clang):
work/llvm-mingw/llvm-mingw-20261202-ucrt-x86_64/bin/clang.exe \
  -target x86_64-w64-mingw32 -O1 -o work/BayonettaRecomp.exe \
  work/obj2/*.o work/gen/xrc_table.c runtime/rt.c \
  -I work/xrc/include -I runtime -include work/gen/xrc_protos.h
work/BayonettaRecomp.exe work/Bayonetta.exe
```

`build-game.ps1` writes `work/obj2` and takes `-Clang <path>`; the link above
uses the same objects.

## Environment (all under work/, all reproducible)

| Thing | Version | Notes |
|---|---|---|
| XRC | `2a2967a` | `tools/build-xrc.ps1` rebuilds it |
| Odin | `dev-2026-12` | patched `core:rexcode` |
| LLVM-MinGW | `20261202` | `x86_64-w64-windows-gnu` |
| Ghidra | 12.2 | function map in `work/tables`, never committed |
| clang (MSVC target) | 23.1.4 | only used for the compile-only check |

## Constraints

Steam install read-only. No game data, lifted C or binaries in git. No global
installs, no PATH changes, nothing outside `work/`.
