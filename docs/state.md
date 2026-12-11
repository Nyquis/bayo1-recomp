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

C++ construction works: the global that started this hunt (`0x05A57944`) is
constructed by initialiser `0x00D7C740`, and the run now reaches Steam
initialisation and then the game's own **window creation**:

```
object 05a57944 initialised by initialiser at 00d7c740
runtime: import not implemented: USER32.dll!SetWindowPos (eip 00c5665f)
```

Two root causes were fixed to get here:

1. **Sections were mapped at RVA, not ImageBase + RVA** (4 MB low). That is why
   the CRT's initialiser table read as zeros.
2. **Ghidra's function bodies can stop before a shared epilogue**, so `xrc`
   emitted "falls through to <addr>" trampolines into the middle of one. The
   export now sizes each function to the next function's entry.

Next:

1. `USER32`: `SetWindowPos` is the current stop; after it comes
   `CreateWindowExA` and the message loop. This is the point where a real host
   window has to exist, because DXVK will need an `HWND`.
2. `SteamInternal_CreateInterface` returns 0 today. The game registers
   callbacks through it, so a fake `ISteamUser`/`ISteamUserStats` will be
   needed before achievements or stats are touched.
3. 2 "falls through" trampolines remain in the translation; each is a candidate
   for the same truncated-size class of bug.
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
