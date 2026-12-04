# Input Layout Guard

An SKSE plugin for Skyrim SE/AE/VR. It stops one broken mesh from turning every NPC face black (or sky-blue), and names the mesh that caused it.

- **Download:** [Nexus Mods](https://www.nexusmods.com/skyrimspecialedition/mods/198519) only. This repository hosts the source code; no binaries are published here.
- **Players:** the Nexus Mods page explains the symptom, what the plugin does, requirements and how to read the log.
- Each Nexus file is built from the matching version tag in this repository, e.g. `v1.1.1`.

## How it works

1. Skyrim caches D3D11 input layouts by `vertexDesc & vertexShader.inputMask`. That key does not identify the vertex shader, and a failed `CreateInputLayout` is cached as NULL.
2. Picture a normal-less mesh whose shader needs `NORMAL`/`BINORMAL`, e.g. a scalp missing `Model_Space_Normals`. It makes the creation fail, and the NULL is then bound for every mesh sharing the key. Vanilla FaceGen heads share that key.
3. The cache can also hold a layout filed under the wrong key. When a particle system is drawn, the engine builds the particle's 40-byte layout while `RendererShadowState::vertexDesc` still holds the previous mesh's format, and caches it under that format. Every later mesh of that format is drawn with the particle layout: positions line up, UVs/normals/colours are read from the wrong bytes. Seen in-game as garbled wards, spell impacts, smoke and drips after loading one particular save, until the game restarts (the trigger was a particle on an item displayed on the player).

The plugin's hooks:

- **`ID3D11Device::CreateInputLayout`** (MinHook). On an engine-originated failure it parses the VS input signature (DXBC `ISGN`). It appends the missing semantics on unbound input slot 15, which reads as zero, retries, and logs the mesh, owner and plugin. With `bFixVertexLayout` it also records every layout created: its elements, the creating shader's signature, and the engine's and the drawn geometry's `vertexDesc` at that moment.
- **`ID3D11DeviceContext::IASetInputLayout`** (MinHook on the d3d11 functions). When a repaired layout is bound, it substitutes a variant built for `RendererShadowState::currentVertexShader`, so every shader sharing the key gets a register-correct layout. It also remembers the layout bound on the immediate context, for the check below.
- **`BSShader::SetupGeometry`** (vtable slot 6) of the Lighting, Effect and Utility shaders. It records the geometry being set up, for attribution and for the check below.
- **`ID3D11Device::CreateVertexShader`** and the immediate context's **`Draw`/`DrawIndexed`/`DrawInstanced`/`DrawIndexedInstanced`** (`bFixVertexLayout`, on by default). At the first draw of each set-up pass it compares the bound layout's element offsets with the geometry's `vertexDesc` (only when the bound stride equals the vertex size, so particles are left alone). On a mismatch it binds, for that draw only, a layout true to the format: one the engine built for that `vertexDesc` and an identical shader signature, or one assembled from the bad layout's elements at the `vertexDesc` offsets with formats copied from an engine layout of that format and built against the bound shader's bytecode. The engine's layout is put back after the draw. Whether a layout reads a `vertexDesc` correctly depends only on that pair, so pairs found to fit are kept in a small per-thread table: a draw whose bound layout (as remembered from `IASetInputLayout`) and `vertexDesc` are in it needs no D3D query at all. Every 64th such draw confirms the remembered layout with `IAGetInputLayout`; if they ever differ, the plugin logs it and queries D3D on every draw for the rest of the session.

Logging: `iLogLevel=0` logs failures, repairs and each fixed mix-up; `1` adds hook and fix details (which draw created the bad layout, the elements of a built layout); `2` logs every layout the engine creates, with the drawn mesh and, for effects, its textures and parent nodes. `bPerfLog=1` (not in the shipped ini) logs the vertex layout check's own cost every 5 s; the timing adds cost of its own.

## Building

Requirements:

- Visual Studio 2022 with the C++ desktop workload
- CMake 3.26+
- [vcpkg](https://github.com/microsoft/vcpkg) with `VCPKG_ROOT` set

```bat
git clone --recursive https://github.com/neoscox/InputLayoutGuard.git
cd InputLayoutGuard
build.bat                          :: build + package InputLayoutGuard-<version>.zip
build.bat "C:\path\to\mod folder"  :: ...and copy the DLL into <folder>\SKSE\Plugins
```

The first build compiles CommonLibSSE-NG and takes a while. CI (`.github/workflows/build.yml`) builds every push to check that the source compiles.

## Repository layout

| Path | |
|---|---|
| `src/main.cpp` | the whole plugin |
| `dist/InputLayoutGuard.ini` | default settings shipped in the archive |
| `extern/CommonLibSSE-NG` | submodule, alandtse/CommonLibVR `ng` @ 7.5.1 |
| `package.ps1` | builds the release archive layout |

## AI assistance

This project was developed with the help of AI (Anthropic's Claude). The AI helped with root-cause analysis, the plugin code and the documentation. The author reviewed the results and tested them in-game.

## License

Copyright (C) 2026 neoscox.

This program is licensed under the **GNU General Public License v3.0 or later** ([LICENSE](LICENSE)). It links CommonLibSSE-NG, which is GPL-3.0-or-later with a Modding Exception and a GPL-3.0 Linking Exception, so the combined plugin is distributed under the GPL.

Third-party components and their licenses are listed in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).
