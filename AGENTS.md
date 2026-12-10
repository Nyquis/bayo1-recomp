# AGENTS.md - bayo1-recomp

Working rules for agents and contributors. The machine-wide
`~/.config/opencode/AGENTS.md` applies; this file wins where it is more
specific.

## Project

Recompiles the Steam PC build of *Bayonetta* (32-bit x86) to portable C with
[XRC](https://github.com/ps4star/XRC), then compiles it as a native 64-bit
program with a hand-written runtime. C99 runtime, Clang, no global installs.

Status: scaffold. There is no build yet; do not invent commands. When a command
is added, run it here before documenting it.

## Read-only inputs

Never write to these:

- the Steam install, `<Steam library>\steamapps\common\Bayonetta`, and
  especially `Bayonetta.exe` and `Bayonetta.laabackup`
- `%WINDIR%\System32` (the host `d3d9.dll`, `d3dx9_43.dll`, `xaudio2_7.dll`)

Copy what you need into `work/` (ignored) and work on the copy. The translator
reads the executable; it must never be modified in place.

## Never commit game data or game code

- No `Bayonetta.exe`, no `.cpk`/`.awb`/`.acb`/`.sfd`/`.sdx`/`.bdx` assets, no
  DLLs, no ROMs, no keys.
- No lifted C, no `gen/`, no compiled game binaries, no function dumps of the
  executable's code. XRC output is game-derived and stays in `work/`.
- `docs/imports-full.txt` is the exception and the boundary: it records which
  Win32/DirectX functions the game calls, which is API usage, not game content.
  Regenerate it with `tools/pe-imports.ps1`; never hand-edit it.
- A patched executable is refused, not translated. Large Address Aware patching
  changes the binary this project depends on.

## Licensing

- This repository is GPL-3.0. XRC is Unlicense, which is compatible.
- WhiteRecomp has no licence: it is a design reference, never a source of code.
- The PC mods in `THIRD-PARTY.md` are reference-only. Do not vendor, patch or
  reimplement their binaries.

## Invariants

- The runtime matches the import table, not the other way round: every module
  in `docs/imports-full.txt` has a named handler in `runtime/`, and
  `d3d9.dll`/`d3dx9_43.dll` are forwarded to the 64-bit system DLLs before any
  native renderer is attempted.
- Guest pointers are 32-bit and host pointers are 64-bit. Every API boundary
  that passes a struct or a pointer goes through explicit marshalling; no
  casting of guest pointers to host pointers.
- Do not claim a phase is done until its pass criteria in `docs/roadmap.md`
  are observed, not inferred.

## Verification pass criteria

- `pwsh -NoProfile -File tools/pe-imports.ps1 -Exe <exe>` runs and its output
  matches `docs/imports-full.txt`.
- No game data, lifted C or binary appears in `git status`.
