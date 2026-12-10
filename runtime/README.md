# runtime

The host side: everything the translated code cannot do by itself. Written
against XRC's interface (`include/xrc.h`), in C99, and owned by this project
because the closest reference implementation carries no licence.

| Module | Provides | Phase |
|---|---|---|
| `win32/` | `KERNEL32`, `USER32`, `ADVAPI32`, `WINMM`, `IMM32`, `GDI32`, `SHELL32`, `OLEPRO32` | 1 |
| `crt/` | `MSVCR100`/`MSVCP100` semantics on the host CRT | 1 |
| `d3d9/` | `IDirect3D9Ex`, `IDirect3DDevice9`, forwarding to the system DLL | 2 |
| `d3dx9/` | `ID3DXEffect`, `ID3DXEffectPool`, `ID3DXBuffer`, `ID3DXConstantTable` | 2 |
| `input/` | XInput, DirectInput 8 | 3 |
| `audio/` | the dynamic `XAudio2_7` boundary used by CRI NcVoice | 3 |
| `steam/` | `steam_api` stub, achievements | 3 |
| `net/` | `WS2_32`, `WLDAP32`, `CRYPT32` stubs | 3 |
| `vulkan/` | native renderer replacing the forwarding shim | 4 |
| `overlay/` | F1 settings menu | 4 |

## The one rule

Guest pointers are 32-bit, host pointers are 64-bit. Every boundary that hands
a struct or pointer to Win32 or to a COM object marshals explicitly. A guest
pointer is never cast to a host pointer, and a host pointer is never stored back
into guest memory.
