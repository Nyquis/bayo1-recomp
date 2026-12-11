# The 32/64 bit boundary, measured

The guest is a 32-bit PE; the host is 64-bit. Everything here was measured by
compiling the same source against the same headers for both targets and printing
`sizeof`/`offsetof`, not assumed:

```
work/slotmap.c   clang -target i686-w64-mingw32 ....... -> slotmap32.exe (guest)
                 clang -target x86_64-w64-mingw32 ..... -> slotmap.exe   (host)
```

## D3D9's own structures

| type | guest | host | verdict |
|---|---|---|---|
| `D3DCAPS9` | 304 | 304 | identical |
| `D3DDISPLAYMODE` | 16 | 16 | identical |
| `D3DDISPLAYMODEEX` | 24 | 24 | identical |
| `D3DMATRIX` | 64 | 64 | identical |
| `D3DVIEWPORT9` | 24 | 24 | identical |
| `D3DLIGHT9` | 104 | 104 | identical |
| `D3DMATERIAL9` | 68 | 68 | identical |
| `D3DADAPTER_IDENTIFIER9` | 1100 | 1104 | prefix-compatible: trailing padding only |
| `D3DPRESENT_PARAMETERS` | 56 | 64 | differs: `HWND` inside |
| `D3DDEVICE_CREATION_PARAMETERS` | 16 | 24 | differs: `HWND` inside |

Consequences:

- A method whose parameters are only scalars or pointers to an *identical*
  struct is forwarded as-is. Guest memory is a real host buffer at a fixed
  address, so a guest pointer is a valid host pointer and the host writes the
  result straight into it.
- `D3DADAPTER_IDENTIFIER9` is written with a copy of the *guest's* size
  (trailing host padding is dropped), never with `sizeof` of the host type.
- `D3DPRESENT_PARAMETERS` and `D3DDEVICE_CREATION_PARAMETERS` are marshalled
  field by field, with the guest's 32-bit window handle translated to the real
  `HWND`.

## Calling convention

`d3d9.h` states it, and it is not the C++ `thiscall` the code suggests:

```
STDMETHOD_(HRESULT, CreateDevice)(THIS_ UINT adapter_idx, ...) PURE;
```

`THIS_` is parameter **1**, passed on the stack like every other argument, and
the callee pops it (`__stdcall`). So a method with N parameters occupies
`4 * (N + 1)` bytes of guest stack, `this` is `arg_i(c, 0)`, and the wrapper
object the game passes is *its own*, not the object the runtime returned — which
is why the host interface is found through the runtime's object table rather
than from `this`.

## Slot numbers

From `offsetof(IDirect3D9ExVtbl, m) / sizeof(void (*)(void))`, generated into
`work/gen/d3d9_slots.h` by `tools/gen-d3d-slots.ps1` from the toolchain's
`d3d9.h`. That file carries, per slot, the argument count, a marshalling flag and
the method name. Regenerate with:

```shell
pwsh -NoProfile -File tools/gen-d3d-slots.ps1
```

The generator also settled two things a hand-written list had wrong: the
interface has 22 slots (`CheckDeviceFormatConversion` and `GetAdapterLUID`
exist), and the device has 134.
