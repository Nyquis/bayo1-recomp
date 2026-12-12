# State

Where the project actually is, so a new session does not have to read a
transcript. Update this file at the end of every working session.

## Status

Phase 1 (boot) and Phase 2 (the device) are **done**, and the game presents
frames. It opens its window, initialises Steam, DirectInput, D3DX and the
D3D9Ex device over DXVK, boots its subsystems, uploads geometry and presents:

```
runtime: d3d9 loaded from ...\work\dxvk\3.2.1\x64\d3d9.dll
runtime: IDirect3D9Ex::CreateDeviceEx -> 00000000
runtime: Present -> 00000000
runtime: Reset(3440x1440, 1 Hz) -> 00000000
runtime: Present -> 00000000
```

After the reset the game streams its CPK data (tens of MB per second) while it
presents; a 60 s run stays alive. The next work is the frame loop itself
(verifying it keeps presenting after loading, then input, audio and saves).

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
  - `GetModuleFileNameA` reports the real path passed on the command line, so
    the game resolves its own directory, `data/`, and the save folder itself.
  - printf family (incl. `vsprintf_s`, `vswprintf_s`), the C math family
    (double on the cdecl stack -> `st(0)`; `_CI*` singles via `fa[]`), secure
    CRT, `wcs*`, C++ construction, COM stubs, Steam (deliberately offline),
    time, window and message pump.

## Compiler helpers the runtime supplies

Ghidra never promoted some VC9 runtime helpers to functions, so a call to one
arrives at the dispatcher with nothing to run. They are `manual` entries in
`runtime/rt.c` (`manual_fns`), not in the override file, because that needs no
retranslation:

| address | what |
|---|---|
| `0x00D77E30` | `__ftol2_sse`: x87 `st(0)` -> int in `eax` (via `fa[0]`) |
| `0x00D77E66` | the same helper's int64 slow path, edx:eax |

## Phase 2: the device

`Direct3DCreate9Ex` now returns a real guest object backed by the host's 64-bit
`d3d9.dll`, and so do `IDirect3DDevice9Ex` and `IDirect3DQuery9`:

```
runtime: Direct3DCreate9Ex -> host 0000..., guest 59332060
runtime: IDirect3D9Ex::CreateDeviceEx -> 00000000 (host device 0000...)
runtime: CreateQuery type 8 -> 00000000
```

The method surface is generated, not hand-written: `tools/gen-d3d-slots.ps1`
reads `d3d9.h` and emits `work/gen/d3d9_slots.h` (argument count, marshalling
flag and name per slot), and a generic forwarder calls any slot whose boundary
does not actually differ. Which ones differ is measured in
[d3d-boundary.md](d3d-boundary.md); only `HWND`-carrying structs and
interface-valued parameters need their own code.

The resource layer is in: vertex declarations, textures, cube textures, vertex
and index buffers, vertex and pixel shaders, state blocks, render targets,
depth-stencil surfaces and swap chains all wrap as guest objects, and the
methods that take or return them are translated in both directions. The
generated table decides which of those a slot does, from the header's own
parameter types.

`D3DXCompileShader` is forwarded to the host's 64-bit `d3dx9_43.dll` and really
compiles: the game's startup `vs_3_0` shader comes back as a 344-byte blob in a
wrapped `ID3DXBuffer`.

Lock and Unlock are staged: `D3DLOCKED_RECT` is 8 bytes in the guest and 16 on
the host, so a raw forward hands the guest half a host pointer to write through.
Each lock now gets a guest staging buffer with the host's pitch (pooled by
power-of-two size, because dynamic buffers are locked every frame), copied back
at Unlock and copied in when the caller expects existing contents.

The object table is growable and recycles: `Release` now releases the host
interface and recycles the slot, and `AddRef` mirrors to the host so a guest
refcount cannot outlive the interface it wraps.

## The renderer: DXVK is in

DXVK is fetched into `work/dxvk/` (x64 `d3d9.dll`, versions 3.2.1, 2.7.1 and
1.10.3 — see [dxvk.md](dxvk.md) for digests, licence and the measurements), and
the runtime loads it by full path, logging the module it actually loaded:

```
runtime: d3d9 loaded from ...\work\dxvk\x64\d3d9.dll
runtime: Direct3DCreate9Ex -> host ..., guest ...
runtime: IDirect3D9Ex::CreateDeviceEx -> 00000000
```

DXVK initialises fully — Vulkan device on the RTX 4090, descriptor-heap binding
model — and on 1.10.3 creates the presenter and a real Vulkan swap chain
(1264x681, `VK_FORMAT_R8G8B8A8_UNORM`, 2 images) before faulting.

## Startup path: what had to be right

Everything below was found from the failing run, in this order, and each line
was measured rather than assumed:

- **Steam interfaces.** `0x00C17B90` asks for 21 interfaces, and the methods of
  the objects it gets back take one stack word at slots 3, 5, 8, `0x2C` and
  `0x34` (call sites `0x00C7734E`, `0x00C773BE`, `0x00C777A6`, `0x00C85318`).
  The `SteamClient` table is a different table because there the same slot
  carries three arguments. Names, slots and arities: [steam-interfaces.md](steam-interfaces.md).
- **DirectInput.** `CreateDevice` hands out a fake `IDirectInputDevice8` whose
  slot arities are the ones its callers use (Release/Acquire/Unacquire one
  word, SetDataFormat two, GetDeviceState/SetCooperativeLevel three). The game
  keeps that device at `0x05BCF908` and polls it every frame.
- **D3DX math.** The Vec3/Matrix/Quaternion helpers are implemented in C
  (stdcall, row-major), along with `GetKeyNameText`, `wcstombs`, the SSE2 libm
  helpers, the registry reads (`RegOpenKeyExA`/`RegCreateKeyExA`/
  `RegQueryValueExA`: a fresh install has no values) and XInput (no pad).
- **Thread startup order.** `_beginthread` threads are created suspended and
  resumed at the creator's next dispatch. `0x00C7BBD0` records "thread running"
  (`0x05BEA8BC`) immediately after `_beginthread` returns; on `0x00C7BB20` that
  worker can finish before that store, and the shutdown wait at `0x00C7B330`
  then waits forever for a dead thread.
- **Critical sections are per object.** Mapping every guest
  `EnterCriticalSection` onto one host lock deadlocked the job graph: the game
  holds a section across a blocking wait, and the thread that had to answer
  then could not enter an unrelated section. Each guest address now gets its
  own recursive host section. Measured: 102 presents and 26 MB read before,
  1773+ presents and 80 MB after.
- **The root path fits in 64 bytes.** `WinMain` copies the game directory into
  a fixed buffer before it does anything else with files. At 63 characters the
  copy fits; at 64 it does not, and the corrupted string makes the
  `SetCurrentDirectoryA("<root>\\data\\")` fail, after which the game runs its
  whole shutdown path without ever opening a CPK. Measured by renaming the same
  copy: 63 boots, 64 does not. This also explains the "pool null-callback
  crash": the 12 workers only ran their null callback during that premature
  shutdown, when their owner object had never been filled. It was never a
  startup race.
- **Messages.** A queue belongs to the thread that owns the window, so worker
  threads pumping `PeekMessage(NULL)` do not drain the main window's queue.
  `WM_PAINT` is validated when dequeued: the window is painted by the
  swapchain, never by GDI, and an unvalidated paint message is re-posted
  forever, which starves a loop that renders when the queue is empty.
- **Device.** `Reset` is marshalled through the presentation-parameters helper.
  `IDirect3DTexture9::GetSurfaceLevel` wraps the returned surface; `d3d_wrap`
  deduplicates by `(kind, host)` and AddRefs on reuse, because repeated calls
  return the same surface and re-wrapping it exhausted the object table.

## Known gaps

- **The frame loop runs and presents, but still submits no indexed scene.** A
  measured 25 s windowed run presents **1280** frames with **7000
  `SetTexture`, 2200 `SetIndices`, 4300 `DrawPrimitive`**, but **zero
  `DrawIndexedPrimitive`** and a scene manager that stays `0`. Every dumped
  frame is all zero (`XRC_DUMPFRAME` at presents 300, 400, 500, 800). CPK reads
  stop at ~80 MB after about 12 s while presenting continues.
- **Input is answered but not read.** DirectInput reports a connected keyboard
  with no keys and XInput reports no pad, so the frontend has no way to take a
  button. An opt-in synthetic tap (`XRC_INPUT_TAP`) made no difference, and the
  game's own UI edge/repeat words stayed zero, so this frontend is not merely
  waiting for input.
- Audio is not implemented; the game tolerates the interface but emits nothing.
- Saves: the registry layer reads nothing, so the game starts from defaults.
  Writing has not been exercised (the file layer only reads).

## Frontend gate: what was tested

The black frame was attacked as "the frontend never advances" rather than as a
drawing bug, with a pass criterion of any one of: scene manager non-null, an
indexed draw, or a non-black frame.

| Test | Result |
|---|---|
| Synthetic input (`XRC_INPUT_TAP`, Enter/Space/Z/A) | no change; UI words stay 0 |
| Steam `UserStatsReceived_t` (offline synthesis, matches the reference) | callback delivered once; no change |
| Intro movie (`syukyaku_A.sfd` missing from this install) | with a stand-in, opens and reads 2.4 MB, then stops; frame still black |
| Colour textures (stage 0) | **never bound** — every `SetTexture` in the run is a vertex-texture sampler (256/257) |
| Failed file opens | only the fresh-save probes and the missing movie |
| COM | one `CoCreateInstance`, for the WASAPI enumerator, then audio is abandoned |

The scene-manager state (`[0xef5a50 + 0x20]`) reads **1 and never advances to
3 (running)**; `0xef5a50` is the object itself, not a pointer to it. Together
with zero stage-0 binds and zero indexed draws, this says the game never enters
its real render path — it is still in the boot sequence before the first scene,
not drawing and failing.

The remaining hypothesis is that the boot sequence waits on the movie/audio
clock: the intro movie reader stops after 2.4 MB, and the only COM object the
game asks for is the WASAPI endpoint enumerator. The reference implements both
(a real movie path and an audio backend) and skips the movies by default, so
this is the one place where its behaviour still differs in a way that matters.

## Reference recompilation (Scarborough, GPL-3.0)

`github.com/Zexyen/scarborough` is an independent Bayonetta PC recompilation
under GPL-3.0, so it can be read and quoted with attribution. It confirmed
three things measured here independently: guest critical sections are per
address (recursive), save files are opened with `FILE_FLAG_OVERLAPPED` and
served synchronously, and the offline path must synthesise
`UserStatsReceived_t` for the game's stats initialisation. Its intro-movie
skip blocks the opens of `B_US_0000.sfd`, `PlatinumGames.sfd` and
`syukyaku_A.sfd` ("the game copes"), which is how the missing `_A` in this
install was explained.

## Diagnostics worth keeping

- `XRC_WATCH=1` prints, every 3 s: import counts and the hottest imports, the
  main thread's `eip`/`esp` with its last dispatches (imports resolved by
  name), and the top device and query slots since the previous tick. It also
  names the handle of every `WaitForSingleObject(INFINITE)` and every
  `CreateSemaphore`/`ReleaseSemaphore`.
- `XRC_DEBUG=1` prints the device slot name for the first 200 device calls, the
  first file opens, every window message handed to the guest, and every fake
  Steam method call with its guest call site. On `exit()` (and on a fatal null
  call) it also dumps the first-call order and the last 200 imports in exact
  order: the startup story in one run.
- `XRC_STEAM_APPID=<n>` overrides the fake `GetAppID`, so the "Steam usable"
  and "Steam skipped" boot paths can be compared without a rebuild.
- `XRC_POOL=1` dumps every job pool each tick: both semaphores per slot with
  live counts, each worker's last import and the call chain to its wait, the
  stage threads above the pools, the per-thread last 16 imports, and every
  semaphore create with its call site. This is what named the deadlocked slot.
- `XRC_STUBINFO=1` prints the stub index of `0xFE000370` and the global stub
  base of each fake table.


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

Run it from `work/g`, the working copy of the install. **The root path must be
at most 63 characters.** The game copies its root into a 64-byte buffer early in
`WinMain`; one character more corrupts the string, `<root>\data\` cannot be
entered, and the game shuts down before it opens a CPK. That is why the copy is
called `g`: at this repository location `work/g` is exactly 63 characters,
`work/game` was 66 and never reached Direct3D. The Steam install
(`...\common\Bayonetta`, 53) was always under the limit, which made the failure
look specific to the copy.

```shell
cd work/g
XRC_D3D9_PATH="<repo>/work/dxvk/3.2.1/x64/d3d9.dll" ../BayonettaRecomp.exe Bayonetta.exe
```

The argument may stay relative: the runtime resolves it before the guest asks
for its module path. Keep the working directory at the game root.

`XRC_D3D9_PATH` selects the DXVK build; without it the runtime looks for
`dxvk/x64/d3d9.dll` beside the executable. `XRC_WATCH=1` adds the progress
watchdog, `XRC_DEBUG=1` the per-call detail.

Nothing is written to the install today; the file layer only reads. Write
redirection has to exist before saves are exercised.

## Environment (all under work/, all reproducible)

| Thing | Version | Notes |
|---|---|---|
| XRC | `2a2967a` | `tools/build-xrc.ps1` rebuilds it |
| Odin | `dev-2026-12` | patched `core:rexcode` |
