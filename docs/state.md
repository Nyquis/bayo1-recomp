# State

Where the project actually is, so a new session does not have to read a
transcript. Update this file at the end of every working session.

## Status

Phase 1 (boot) is done: the game opens its own window, shows it, starts and
joins its twelve-worker thread pool, mounts `data/data00_jp.cpk` and runs its
own CDK job queue. It does not reach `Direct3DCreate9Ex` yet.

```
runtime: CreateWindowExA -> host 00000000960C60, guest 00010001
runtime: thread 0004000c started at 00c63300 ...
runtime: cwd -> "...\Bayonetta\data\" (ok)
runtime: FindFirstFileA "...\data\*" -> .
runtime: CreateFileA "...\data\data00_jp.cpk" -> ok
```

## What works

- Translation: 41,724 functions, 99.92% (35 need overrides).
- Build: pages compile in ~60 s on 8 jobs; xrc regenerates in ~25 s.
- Runtime: `runtime/rt.c`, 453 imports bound.
  - guest memory at `0x7FFF0000`, PE sections at `ImageBase + RVA`, IAT slots
    bound and named, guest TEB (`fs:`) with SEH head, TLS array.
  - per-thread `XCtx` (each guest thread has its own, on its own stack),
    1 MB guest stack per thread, real host threads, real semaphores, events,
    thread ids and `OpenThread` joins.
  - **file layer over the host**: `CreateFileA`, `ReadFile`, `WriteFile`,
    `SetFilePointer`, `GetFileSize`, `GetFileType`, `FlushFileBuffers`,
    `DeleteFileA`, `MoveFileA`, `CreateDirectoryA`, `GetFileAttributesA`,
    `FindFirstFileA`/`FindNextFileA`/`FindClose`, `Set`/`GetCurrentDirectoryA`.
    Guest paths *are* host paths; nothing is copied or virtualised yet.
  - `GetModuleFileNameA` reports the real path passed on the command line, so
    the game resolves its own directory, `data/`, and the save folder itself.
  - printf family (incl. `vsprintf_s`, `vswprintf_s`), secure CRT, `wcs*`,
    C++ construction, COM stubs, Steam (deliberately offline), time, window and
    message pump.

## The current blocker

The CPK mount never finishes. The job queue at `0x00CD8A63` pops the same read
job forever, and each pass reads 2048 bytes from **offset 0** of
`data00_jp.cpk`:

```
SetFilePointer dist 0 method 0 -> pos 0
ReadFile 2048 -> 2048        (from 00cd86a3, caller 00cd644a)
```

Call chain, established from the guest frame pointer at the `ReadFile` call:

```
00cd8a63  job queue pop/call/complete
00cd1717  job body
00cd2c2f  stream state machine (5 states)
00cd29ff  state 2 - issue chunked read
00cd28f5  direct vs decoded read
00cd6411  handle->read  ([handle+0x18])
00cd862d  seek + ReadFile, returns the byte count
```

`FUN_00cd291d` advances the stream position (`esi[0x15] += bytes`) only in its
completion branch, which runs when `FUN_00cd6450` says the read is done and
`FUN_00cd648f` returns the transferred count. The position stays 0 across
millions of iterations, so the completion branch is not being taken — or the
stream object is rebuilt every pass. Both are cheap to distinguish: log
`FUN_00cd6450` / `FUN_00cd648f` results, or the identity of `esi` at
`0x00CD2C03`.

## Tools that now exist

- **Progress watchdog**: `XRC_WATCH=1` prints every 3 s how many imports ran,
  how many are distinct, and how many bytes were read — the cheapest "is it
  progressing?" answer, since guest code that spins never reaches an import.
- **First-call order**: the watchdog also prints each import in the order it
  was first reached. This is the startup story, and it is what showed that the
  game was bailing out before `Direct3DCreate9Ex`.
- **Frame walk**: reading `c->ebp` in an import gives the guest's frame chain,
  so `[ebp+4]`, then `[[ebp]]+4`, … prints the call path without a tracer.
  Faster than `-finstrument-functions` for a single question.
- **Import ring**: last 4096 `(name, eax)` pairs, dumped at `exit()`.
- **Function tracer**: `-finstrument-functions` on the pages, ring resolved to
  guest addresses. `XRC_INLINE=0` when a hook "never fires" — xrc inlines
  21,301 functions by default and hides them.
- **Overrides**: `manual` (replaced) and `wrapped` (traced) via
  `overrides/Bayonetta/overrides.tsv`.
- `XRC_DEBUG=1` enables the per-call detail (file opens, path probes).

## Commands

```shell
pwsh -NoProfile -File tools/translate.ps1     # xrc -> work/gen, ~25 s
pwsh -NoProfile -File tools/build-game.ps1    # pages -> work/obj2, ~60 s
# link (mingw clang):
work/llvm-mingw/llvm-mingw-20261202-ucrt-x86_64/bin/clang.exe \
  -target x86_64-w64-mingw32 -O1 -o work/BayonettaRecomp.exe \
  work/obj2/*.o work/gen/xrc_table.c runtime/rt.c \
  -I work/xrc/include -I runtime -include work/gen/xrc_protos.h -lwinmm
```

Run it **from the install directory**, with the install's exe as the argument.
The game resolves `data/` from its own module path, so the working directory
must be the install or the CPK is never found:

```shell
cd "<Steam library>/steamapps/common/Bayonetta"
<repo>/work/BayonettaRecomp.exe Bayonetta.exe
```

Nothing is written to the install today; the file layer only reads. Write
redirection has to exist before saves are exercised.

## Environment (all under work/, all reproducible)

| Thing | Version | Notes |
|---|---|---|
| XRC | `2a2967a` | `tools/build-xrc.ps1` rebuilds it |
| Odin | `dev-2026-12` | patched `core:rexcode` |
