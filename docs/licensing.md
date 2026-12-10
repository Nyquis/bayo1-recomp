# Licensing

## This repository

GPL-3.0. XRC is Unlicense (public domain dedication), which can be combined
with GPL-3.0 code without conflict.

## Components

| Component | Licence | Use |
|---|---|---|
| [XRC](https://github.com/ps4star/XRC) | Unlicense | the x86-to-C translator; vendored or pinned, never modified silently |
| [WhiteRecomp](https://github.com/ps4star/WhiteRecomp) | **none declared** | design reference only. No code, filenames or assets copied |
| [DXVK](https://github.com/doitsujin/dxvk) | zlib/libpng | Phase 2 onward: the Vulkan-backed D3D9 the runtime marshals onto. Loaded as a DLL, never vendored; zlib combines with GPL-3.0 |
| System `d3dx9_43.dll`, `xaudio2_7.dll` | Microsoft redistributables | loaded at run time from the user's own Windows, never redistributed |

WhiteRecomp has no `LICENSE` file and GitHub reports no recognised licence.
Absent a licence, the default is all rights reserved: reading its README for the
shape of the user experience is fine, copying its runtime is not. This project
therefore writes its own runtime against XRC's documented interface.

## The PC mods, as reference

These are not dependencies. A 64-bit recompiled binary cannot load any of them.
They are recorded here because they define what "fixed" means, and because
their licence status is a reason not to build on them.

| Mod | Author | Verified status | Consequence |
|---|---|---|---|
| High Refresh Rate / FPS Fix (`d3dx9_43.dll`) | fevelezs | Nexus #116 v1.2.0 (19 Oct 2026) says **0BSD** with source; GameBanana #718491 metadata says **CC BY-NC-ND 4.0** | contradictory; never vendor, never fork |
| Luma for Bayonetta (ReShade add-on) | DristoforColumb | Nexus #126 (6 Dec 2026); "open source and free", licence unnamed, no public repository found. Framework (Filoppi) is **custom MIT**: attribution, commercial use by permission | framework terms OK; the game mod's terms are unverified |
| BayoHook (`dinput8.dll`) | SSSiyan | GitHub repository, **no LICENSE file** | all rights reserved |
| Bayonetta Essentials (`winmm.dll`) | Skyth | GameBanana #533310, **no licence stated** | all rights reserved |
| BAYONETTA-Any-Aspect-Ratio (`dinput8.dll`) | TLin-Y | **MIT**, with a carve-out for third-party content | redistributable with attribution; still not loadable here |
| 4GB LAA patched `Bayonetta.exe` | oceaniccamred | no licence; a modified copy of a copyrighted binary | unshippable under any licence |

Two further constraints follow from the above:

- **A patched executable is refused.** The project translates an unmodified
  `Bayonetta.exe`; a Large Address Aware patch changes the bytes being
  translated and is unnecessary in a 64-bit build.
- **No game data.** No `.cpk`, `.awb`, `.acb`, `.sfd`, `.sdx`, `.bdx`, models,
  textures, audio, movies, keys or lifted code may be committed here.
  `docs/imports-full.txt` is API usage only.

## Trademarks

*Bayonetta* is a trademark of SEGA and PlatinumGames. This project is
unaffiliated and names the game only to state compatibility.
