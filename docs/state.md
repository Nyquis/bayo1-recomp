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

`0x05A57944` (in `.data`) is used as a COM-style object (`[obj] -> vtable ->
[+0x10]`) and its vtable pointer is zero. Verified facts:

- **The CRT's initialiser lists are genuinely empty in this binary.** The
  startup calls `_initterm(0x00d9c760, 0x00d9d6b4)` and
  `_initterm_e(0x00d9d6b8, 0x00d9d6c8)`, and both ranges are inside `.data`'s
  *uninitialised* tail: the section is 82 MB virtual but only 1 MB on disk, and
  `0xd9c760` is past the file-backed part. So zero entries is correct
  behaviour, not a mapping bug, and this game has no C++ static initialisers.
- Therefore every global object is constructed by **game code**, on a path
  this run has not taken.
- No instruction stores to `0x05A57944` by absolute address (byte scan for
  `c7 05`/`a3`/`89 0d` found none); the 20 references are `push imm` and
  `mov ecx, imm` followed by virtual calls through `0x00C58070` /
  `0x00C57FF0` / `0x00C6EAF0`. The constructor must write the vtable through a
  register.

Next probes, in order:

1. Find the callers of `0x0049D700` (direct `call` scan) and walk the startup
   order back from there.
2. Find where the vtable itself lives: the class's vtable is a `.rdata` table
   whose slot `+0x10` is called; locating it names the class, and the
   compiler's constructor for it is then findable by its `mov [reg], vtable`
   store.
3. Keep `GetProcAddress` / `LoadLibraryA` in mind: a registration step that
   silently returned 0 would look exactly like this.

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
