# DXVK: which version, and what it does here

The renderer target is DXVK's `d3d9` over Vulkan. This records what was chosen,
why, how it is verified, and what happened when it was run.

## Licence

DXVK is **zlib/libpng** (`LICENSE` in the DXVK repository, fetched from the
v3.2.1 tag). That is GPL-3.0-compatible, so there is no conflict with this
project's licence.

It is also not linked: the runtime loads `d3d9.dll` at run time, exactly as the
original game loaded the system one. The binaries live in `work/`, which is not
committed, and each directory carries a `LICENCE-NOTICE.txt` with the copyright
line and where the text came from.

## Versions fetched

All are official GitHub release assets of `doitsujin/dxvk`, x64, `d3d9.dll` only.

| version | released | archive sha-256 | published digest |
|---|---|---|---|
| 3.2.1 | 2026-12-08 | `1879891733…22405c` | matches GitHub's asset digest |
| 2.7.1 | 2025-08-30 | `d85ce7c79f…13ce87` | matches GitHub's asset digest |
| 1.10.3 | 2022-08-02 | `8d1a3c9127…96fd53c6` | **none published** (pre-dates digests) |

Reproduce:

```shell
curl -L -o dxvk-3.2.1.tar.gz https://github.com/doitsujin/dxvk/releases/download/v3.2.1/dxvk-3.2.1.tar.gz
# sha256 18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c
tar -xzf dxvk-3.2.1.tar.gz
```

The runtime picks the DLL up from `<exe>\dxvk\x64\d3d9.dll`, or from
`XRC_D3D9_PATH` when set, and logs the module it actually loaded — so there is
never a question of which `d3d9.dll` served the call.

## Which one is "best"

Not settled, and the honest answer is version-specific to a fault we have not
explained.

| version | in our runtime |
|---|---|
| 3.2.1 | `IDirect3D9Ex` and the device are created; faults inside the swap-chain setup, before the presenter exists |
| 2.7.1 | same fault, same stage |
| 1.10.3 | **reaches further**: the presenter and a real Vulkan swap chain are created (1264x681, `VK_FORMAT_R8G8B8A8_UNORM`, 2 images), then faults |
| dxvk-async 2.0 (Sporif) | same as 1.10.3 — presenter created, faults immediately after (`d3d9.dll+0x1b97c`) |

`dxvk-async` is DXVK plus the async pipeline patch, same zlib licence, same
behaviour here: the patch changes shader compilation, not swap-chain setup, so
it was never likely to move this fault.

**The async patch is obsolete and does not need to be tracked.** Its whole
purpose was to stop shader compilation blocking the main thread, and current
DXVK does that itself — 3.0 offloaded shader compilation to worker threads
entirely, and 3.2.1's `dxvk.options`/`dxvk.conf` have no `enableAsync` entry at
all. So upstream `main` (3.2.1 today) is the correct target, and the fork adds
nothing.

That also closes the version question. The code that faults is unchanged in
current main: `D3D9SwapChainEx` still runs `CreatePresenter()` and then
`CreateBackBuffers()`, and that function still ends with

```cpp
for (size_t i = 0; i < m_backBuffers.size(); i++)
  images.push_back(m_backBuffers[i]->GetCommonTexture()->GetImage());
```

unguarded (line 878 in 3.2.1). Four versions spanning 2022 to 2026 fail at the
same place for the same reason.

3.2.1 is the one to target long term — it is current, its D3D9 backend has had
four years of work since 1.10.3, and its fixes include buffer-upload handling
aimed specifically at 32-bit D3D9 titles. But 1.10.3 is the only version that
has produced a presenter here so far, so it is the better *current* control.

## The control that makes this a runtime problem, not a DXVK one

`work/dxvktest.c` is a 60-line native x64 program: window, `Direct3D9Ex`,
`CreateDeviceEx`, five `Clear`+`PresentEx` calls. Given the same DLL, the same
window style and size, the same presentation parameters (adapter 0, HAL,
`0x44`, `A8R8G8B8`, `BackBufferCount` 0, vsync), the same 4 GB guest-memory
reservation at `0x7FFF0000`, and the same preceding adapter queries, it
**succeeds and presents five frames** on both 3.2.1 and 1.10.3.

So the fault is something about our process, not the parameters and not the
version.

Ruled out by measurement, one property at a time, using that control:

- the presentation parameters — format, `BackBufferCount` 0, multisampling,
  swap effect, vsync, and the `AutoDepthStencilFormat` case below;
- the window: valid, visible, class and client size correct, at 0,0 on the
  primary monitor (3440x1440), created before or after the DLL is loaded;
- the adapter index (0) and device type (HAL), the creation flags (`0x44`);
- the calling thread — the same host thread that created the window;
- twelve idle threads in the process;
- the host stack — linking with a 16 MB reserve changes nothing;
- COM initialisation;
- the 4 GB guest-memory reservation at `0x7FFF0000`;
- the preceding `IDirect3D9Ex` adapter queries;
- 1.10.3 versus 2.7.1 versus 3.2.1 (all three fail in-process).

At the fault, DXVK 1.10.3 has already created one presenter
(`VK_PRESENT_MODE_IMMEDIATE_KHR`, 2 images) and dies creating the second, the
vertical-sync one (`VK_PRESENT_MODE_FIFO_KHR`, 3 images). The instruction is

```
d3d9.dll+0xddd0   mov rax, [rsi + 0x48]
d3d9.dll+0xddd4   test byte [rax + 0x1c], 2
```

with `rax` 0 and `rsi` = `0x76F194D0`. Recording what was actually touched
(`ExceptionInformation[1]`) says the second instruction faults on
**address `0x1C`**: `rax` was zero, so the load from `[rsi+0x48]` returned null
and the flag test then dereferenced null + 0x1C. `rsi` itself is not a plausible
object pointer — it is the low half of a heap pointer in the same allocation
region as `rbx`, so the object pointer reaches that code truncated to 32 bits.

`d3d9.deferSurfaceCreation` True and False both fail at the same `0x1C`, so the
fault is not in the deferred-first-present path either.

## Two real bugs this exercise found

1. **`AutoDepthStencilFormat`.** The game passes `D24S8` with
   `EnableAutoDepthStencil = FALSE`. D3D9 documents that field as ignored in
   that case; DXVK validates it anyway and rejects the device with
   `D3DERR_INVALIDCALL` — reproduced in isolation. The runtime now normalises it
   to `D3DFMT_UNKNOWN` when the flag is off, which is what the API says the
   field means.
2. **COM was faked.** `CoInitializeEx` returned `S_OK` without initialising the
   apartment. It, `CoInitialize`, `OleInitialize` and `CoUninitialize` now call
   the real thing on the guest thread's own host thread.

## What the source says the fault is doing

Read from DXVK 2.0 (`src/d3d9/d3d9_swapchain.cpp`), the constructor of
`D3D9SwapChainEx` runs:

```
CreatePresenter();                            // logs "Actual swap chain properties"
CreateBackBuffers(m_presentParams.BackBufferCount);
CreateBlitter();
CreateHud();
InitRamp();
```

The log line we stop after is `CreatePresenter()`'s. The fault is therefore in
`CreateBackBuffers()` (line ~877), which ends its image setup with

```cpp
m_backBuffers[i] = new D3D9Surface(m_parent, &desc, this, nullptr);
...
auto swapImage = m_backBuffers[0]->GetCommonTexture()->GetImage();
```

Both the surface allocation and `GetCommonTexture()` can come back null, and the
second dereference is unguarded. Every input to `desc` is identical to the
control's (1264x681, A8R8G8B8, multisample 0, DEFAULT/RENDERTARGET), so the null
is a state difference in the device, not in the request.

Note this also explains the earlier black-box confusion: the same code path
returns `D3DERR_INVALIDCALL` when the request is invalid (the
`AutoDepthStencilFormat` case) and dereferences null when something upstream is
missing — one path, two visible outcomes.

## Next

Reading the source has moved this from "somewhere in swap-chain setup" to one
function and one unguarded dereference: `GetCommonTexture()` in
`CreateBackBuffers`. The next step is a DXVK build with symbols (or a debugger
breakpoint at that line) to see which of the two returns null, then what left it
null. That is a build, not a guess.

Black-box bisection has run out. The next step is DXVK's own source at
`d3d9.dll+0xddd0`, in the swap-chain creation that follows the first presenter —
look for a pointer that can arrive as the low half of a host pointer — rather
than another property of our process being guessed at.

Two shortcuts were missed earlier and are worth remembering: the answer was in
the logs all along twice (the failing run stops exactly where the working one
prints `Presenter: Actual swap chain properties`, and the `AutoDepthStencilFormat`
rejection is the same `D3DERR_INVALIDCALL` constant as the faulting
instruction), and DXVK's manual says which `D3DPRESENT_PARAMETERS` fields are
ignored when the matching flag is off. Read the log diff and the documentation
before bisecting.

## Solved: the fault was ours, twice

Both failures were in this runtime's 32/64 boundary, and both were pointer-size
mistakes in the same helper.

1. **`fwd_call` took its arguments as `u32`.** Every host interface pointer we
   translated for DXVK was truncated to 32 bits — the `rsi = 0xE37F98B0`-style
   value behind the null dereferences. The standalone control never saw it
   because it calls the vtable directly in C with correct types.
2. **`forward` passed guest pointers raw.** Guest memory lives at `xrc_mem`
   (0x7FFF0000), so a guest stack address such as `0x00EFFDB0` is not a valid
   host pointer at all. The first interface method with a `RECT*` or `DWORD*`
   argument faulted on it; that is the fault that moved to `d3d9.dll+0x436a36`
   touching `0x00EFFDB0`.

And a smaller one: `GetAdapterIdentifier` copied the 1104-byte host struct into
the 1100-byte guest struct; it now copies the guest size.

`tools/gen-d3d-slots.ps1` now classifies every parameter — scalar, interface
(translate to the host object) or guest pointer (rebase into guest memory) — so
the answer comes from the header rather than from a comment. With that in place
DXVK creates the device in-process, the game compiles its `vs_3_0` shader (344
bytes) and asks for the shader's constant table.

The rule worth keeping: every value crossing the boundary needs an explicit
answer to "32-bit, host pointer, or interface", and that answer belongs in the
generated table.

## Next

`D3DXGetShaderConstantTable`, then the rest of the D3DX surface the game uses
(`D3DXCreateTextureFromFileInMemoryEx`, the matrix helpers). Ordinary forwarding
work now, with the boundary rules established.
