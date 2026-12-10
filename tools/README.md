# tools

Small, self-contained helpers. Each one is runnable on its own and writes only
inside `work/` or to stdout.

| Tool | Purpose |
|---|---|
| `pe-imports.ps1` | Lists a PE file's import table, one `module<TAB>function` line each |
| `build-xrc.ps1` | Downloads a pinned Odin, applies XRC's i386 decoder patch, builds `work/xrc/xrc.exe` |
| `ghidra/ExportFunctionMap.java` | Ghidra post-script: exports `function_map.csv` for XRC |
| `build-game.ps1` | Compiles the generated pages and writes `work/obj/*.o` (no link yet) |
| `translate.ps1` | Runs xrc with the two build flags this runtime needs, and writes the prototypes header |

## Import inventory

```shell
pwsh -NoProfile -File tools/pe-imports.ps1 -Exe <path-to-Bayonetta.exe>
```

`docs/imports-full.txt` is this tool's output for an unmodified Steam
executable. If the two disagree, the executable has changed and the inventory
in `docs/imports.md` needs revisiting.

## Translation toolchain

```shell
git clone --depth 1 https://github.com/ps4star/XRC work/xrc
pwsh -NoProfile -File tools/build-xrc.ps1
```

XRC is Odin, and its i386 decoder needs `patches/odin-rexcode-i386.patch`. Odin
releases ship `core/` as source, so a prebuilt `odin.exe` plus the patch is
enough — Odin itself is not rebuilt. The script pins the Odin release by
SHA-256 and skips the patch when it is already applied.

One trap it handles: `work/odin/dist` sits inside this git repository, so
`git apply` resolves patch paths against the repository root and silently
reports "Skipped patch" for every file. The script re-roots them with
`--directory`.

## Function map
```shell
analyzeHeadless work/ghidra-projects Bayonetta -import work/Bayonetta.exe \
  -scriptPath tools/ghidra -postScript ExportFunctionMap.java work/ghidra/function_map.csv
```

Full analysis of this executable takes about 6.5 minutes. The map stays in
`work/tables/` and is passed to XRC with `--data`; it is game-derived and is
never committed.

## Link and run

```shell
work/llvm-mingw/llvm-mingw-20261202-ucrt-x86_64/bin/clang.exe \
  -target x86_64-w64-mingw32 -O1 -o work/BayonettaRecomp.exe \
  work/obj2/*.o work/gen/xrc_table.c runtime/rt.c \
  -I work/xrc/include -I runtime -include work/gen/xrc_protos.h

work/BayonettaRecomp.exe work/Bayonetta.exe
```

`runtime/rt.c` reserves the 4 GB guest block, maps the sections, binds the
import slots and calls the entry. It stops at the first import it has not
implemented and prints its name; that name is the next thing to implement.
