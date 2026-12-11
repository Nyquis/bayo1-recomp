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
version. What has been ruled out by measurement: the presentation parameters,
the window handle (valid, visible, right class and size), the size, the
DPI/desktop, the adapter index, the calling thread (same thread as the window),
the host stack (16 MB reserves make no difference), COM initialisation, and the
guest-memory reservation.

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

## Next

The remaining difference between the control and the runtime has to be found by
reproducing our process in the control, one property at a time. Untested
candidates, cheapest first: the twelve idle guest worker threads; DXVK being
loaded after the guest heap has grown; and the window being created before the
DLL is loaded. If one of them reproduces the fault, it is a runtime bug with a
runtime fix; if none does, the next step is DXVK source at the faulting
instruction rather than more black-box bisection.
