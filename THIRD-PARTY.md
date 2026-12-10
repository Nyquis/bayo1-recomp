# Third-party components

## Used by this project

| Component | Licence | Form |
|---|---|---|
| [XRC](https://github.com/ps4star/XRC) | Unlicense | translator; obtained separately and pinned, not committed as source |
| [DXVK](https://github.com/doitsujin/dxvk) | **zlib/libpng** | Phase 2 onward: loaded as a 64-bit `d3d9.dll` and driven through our `IDirect3D9Ex`/`IDirect3DDevice9` marshalling. Not linked, not vendored; the user supplies the build |
| LLVM-MinGW / Clang | Apache-2.0 with LLVM exceptions | build toolchain, installed by the user |
| FFmpeg | LGPL-2.1+ | Phase 3 movie playback, user-provided |

## Provided by the host, never redistributed

`d3dx9_43.dll` and `xaudio2_7.dll` are loaded from the user's own Windows
installation at run time. `d3d9.dll` is DXVK's, not Microsoft's, from Phase 2
onward (see above).

## Reference only

These PC mods are not dependencies and are not distributed here. They are
recorded as the specification for what the runtime must do natively.

| Mod | Author | Licence status |
|---|---|---|
| High Refresh Rate / FPS Fix | fevelezs | 0BSD claimed on Nexus; CC BY-NC-ND 4.0 on GameBanana - unresolved |
| Luma for Bayonetta | DristoforColumb | unnamed; no public repository found |
| BayoHook | SSSiyan | none (all rights reserved) |
| Bayonetta Essentials | Skyth | none stated |
| BAYONETTA-Any-Aspect-Ratio | TLin-Y | MIT |
| 4GB LAA patched executable | oceaniccamred | none; modified game binary |

Reasoning and evidence: [docs/licensing.md](docs/licensing.md).
