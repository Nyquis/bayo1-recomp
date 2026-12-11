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

Execution reaches `WinMain` (`0x0049E870`) and the CRT's initialisers now run
(`_initterm(0x00d9d6b8, 0x00d9d6c8)`: 3 entries). It then dies on

```
a call to 004427a8: no function there (esp 00efff54, return 050a57d0)
```

`0x004427A8` is the **epilogue** of the function that ends at `0x004427AA`
(`pop esi; pop ebx; ret`) and appears **nowhere in the image as a value**
(0 references). So it is a *computed* target: a bad function pointer or a
partially-written object, not a missing translation. Adding it to the function
map splits a real function and makes things worse — tried, reverted.

Next, in order:

1. ~~Log the three initialiser addresses~~ **Done (2026-12-11).** 23
   initialisers run; the last is `0x00D7B390`, which constructs the global at
   **`0x50A57D0`** through the constructor `0x00442D60`.
2. `0x00442D60` builds sub-objects at `+0x4C4` (16 of them), `+0x5C4`,
   `+0x774`, `+0x1038`, `+0x18FC`, calling `0x00442740` for each. The bad
   pointer appears inside that chain — and the bogus return address equals the
   object's own base (`0x50A57D0`), which is a return-address/stack mixup, not
   a missing function.
3. Instrument the calls inside `0x00442740` (esp and eip per call) and compare
   against the disassembly; also check the helper `0x00C5C2D0` it calls
   repeatedly for a mistranslation.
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
