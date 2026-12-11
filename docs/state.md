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

The game completes CRT startup, C++ construction, COM, Steam (deliberately
offline), string setup and reaches its **renderer setup**, wrapped in D3DPERF
markers — then tears down immediately:

```
d3d9!D3DPERF_BeginEvent -> 0
d3d9!D3DPERF_EndEvent   -> 0
... DeleteCriticalSection / HeapFree / HeapDestroy teardown ...
exit(0) from 00d7810a
```

No `USER32` call and no `Direct3DCreate9Ex` in between. The decision to stop is
therefore a **state check**, not a failed import: something we never provided
is read, and the code treats it as "cannot continue".

Also visible: `GetWindowRect` / `AdjustWindowRect` / `SetWindowPos` run earlier
against a window that was never created (`CreateWindowExA` is never called).

Next: find the function between the D3DPERF pair and the teardown and the
global it tests. `0x00520F40` is a map-lookup helper (returns `eax+4` or 0);
`0x004E2930` uses it for a config string with a fallback, so the stop is after
that.

## Tools that now exist

- **Function tracer**: `-finstrument-functions` on the pages, ring resolved to
  guest addresses, dumped at exit. Filter by address range to keep it readable.
  `XRC_INLINE=0` when a hook "never fires" — xrc inlines 21,301 functions by
  default and hides them.
- **Import ring**: last 4096 `(name, eax)` pairs, dumped at exit. This is what
  located the D3DPERF/teardown boundary.
- **Named stops**: any unimplemented import stops the run with its name.
- **Overrides**: `manual` (replaced) and `wrapped` (traced) via
  `overrides/Bayonetta/overrides.tsv`.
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
