# State

Where the project actually is, so a new session does not have to read a
transcript. Update this file at the end of every working session.

## Status

Phase 1 (boot) is **done**. The game opens its own window, starts and joins its
twelve-worker pool, mounts `data/data00_jp.cpk`, boots its engine subsystems and
reaches the renderer:

```
runtime: CreateWindowExA -> host 00000000960C60, guest 00010001
runtime: CreateFileA "...\data\data00_jp.cpk" -> ok
runtime: Direct3DCreate9Ex(00000020) reached
```

Phase 2 (the device) is the current work: `Direct3DCreate9Ex` returns
`D3DERR_INVALIDCALL` from the stub, so the game cannot create the device and
never presents a frame.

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

## The current blocker: D3DX texture creation

The device works through DXVK, the game compiles its `vs_3_0` shader, gets its
`ID3DXConstantTable`, sets shader constants - and now asks for textures:

```
runtime: IDirect3D9Ex::CreateDeviceEx -> 00000000
runtime: D3DXCompileShader(VS, vs_3_0) -> 00000000, 344 bytes
runtime: D3DXGetShaderConstantTable -> 00000000
runtime: import not implemented: d3dx9_43.dll!D3DXCreateTexture
```

`D3DXCreateTexture`, `D3DXCreateCubeTexture`,
`D3DXCreateTextureFromFileInMemoryEx` and
`D3DXCreateCubeTextureFromFileInMemoryEx` are implemented: device translated,
source bytes rebound into guest memory, returned interface wrapped. One thing
learned: the game passes its **own** device wrapper to D3DX, not the object this
runtime returned, so the device is resolved by falling back to the live device -
the same rule the vtable dispatchers already followed.

The run now stops on a return-address check just after the texture work:

```
runtime: call to 00cf2330 returned to 00000000, expected 00000000
```

Both addresses are zero, so the callee's own `ret` popped a zero - something is
pushing a null return address, or a call is being made with the stack already
misaligned by one pop. The first thing to check is the arity of each D3DX import
that ran before it (`WINAPI`, so the callee pops): `D3DXCreateTexture` is eight
parameters, the two `FromFileInMemoryEx` fifteen and fourteen.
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
