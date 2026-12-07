# daybun engine (dgcore)

The small game engine behind [daybun](https://daybun.com): a C11 core with Lua 5.4 game scripts on top of SDL2.
It runs daybun on handheld retro consoles — **Miyoo Mini Plus** (Onion OS) and **Anbernic RG35XX Pro**
(ROCKNIX and muOS) — on Linux and Windows desktops, and in the browser via Emscripten.

Games are plain Lua folders (`main.lua` with `init()`, `update()`, `draw()`), run at a fixed 60 ticks per second
on a 320×240 screen (640×480 HD mode on stronger devices), and behave the same on every platform.

Repository: https://github.com/cueqzapper/daybun-engine

## Features

- **Lua sandbox**: each game runs in a restricted Lua 5.4 environment (no `io`, `os`, `debug`, `package`; memory and
  instruction limits; modules only from the game's own folder via `dg.include`, shared engine libraries via `dg.lib`).
  A small key/value save store per game.
- **2D**: sprites, shapes, pixel font text, particles (`fx`), UI helpers (`ui`), a built-in synthesizer (`sfx`, no sound files needed).
- **Renderer modules** (all optional, usable from Lua):
  - `ray` – height-cell raycaster (Wolfenstein-style grid, Build/Quake-like architecture)
  - `vox` – Voxel Space terrain (height + colour map)
  - `m7` – Mode 7 ground plane with billboards
  - `road` – segment-based pseudo-3D road
  - `g3d` – one polygon rasterizer and model registry shared by all renderers (PS1 look)
  - `tmap` – tile worlds with collision sensors
  - `blk` – block-voxel world (raycast per pixel, light, cutaway view)
  - `sky` – dynamic sky: atmosphere, clouds, sun/moon/stars, time of day, weather
  - `post` – post-processing effects
- **CPU first, GPU optional**: software rendering spread over all cores; optional OpenGL ES 3.0 path on devices that have it
  (e.g. RG35XX Pro under ROCKNIX). Deterministic float settings (`-ffp-contract=off`, no fast-math).
- **Device profiles** (`device/*.ini`): screen, buttons, audio, GPU per device. `device/headless.ini` runs without a window
  for tests and CI.
- **Test mode**: `--ticks`, `--input` (key script), `--shots` (screenshots at fixed ticks), `--fast`.

Code comments are mostly in German.

## Build

Needs Python 3.10+. `setup` downloads pinned dependencies (each checked by SHA-256) into `tools/`, `third_party/`
and `sysroot/`: Zig 0.16 for your host (Linux x86_64/aarch64 or Windows), Lua 5.4.9, SDL 2.32 headers (+ Windows DLL),
`stb_image.h`, and the SDL2 library of Onion OS (Miyoo link target).

```sh
python dg.py setup
```

**Linux desktop / headless** (system compiler and system SDL2, e.g. `apt install build-essential libsdl2-dev`):

```sh
python dg.py native            # -> build/native/dgrun
```

**Handheld cross builds** (Zig, no Docker, no extra toolchains):

```sh
python dg.py build miyoo       # Miyoo Mini Plus, ARMv7, glibc 2.27   -> build/miyoo/dgrun
python dg.py build rg35xx      # Anbernic RG35XX Pro, AArch64, glibc 2.28 -> build/rg35xx/dgrun
python dg.py build rg35xx-hd   # same in 640×480
python dg.py check             # architecture, glibc version and libraries of the device binaries
```

**Windows desktop** (from Windows or cross from Linux): `python dg.py build desktop` (320×240) or `desktop-hd` (640×480).

On the RG35XX, SDL2 comes from the system; on the Miyoo the app ships Onion's SDL2 in its `lib/` folder.

## Run the hello example

```sh
./build/native/dgrun examples/hello --device device/desktop.ini
```

Arrows move, A (Z or Space) jumps, B (X) changes colour. Without a window, with a key script and screenshots:

```sh
./build/native/dgrun examples/hello --device device/headless.ini --fast --ticks 240 \
    --input examples/hello/keys.txt --shots 20,110,240 --shot hello_%ld.bmp
```

## Folders

| Path | Content |
|---|---|
| `src/` | the C core (`main.c` platform layer, renderer modules, Lua bindings) and embedded Lua (`*.lua` -> `*_lua.h`) |
| `lib/` | shared Lua libraries for games (`dg.lib("name")`), embedded into `src/dg_lib_lua.h` by `python dg.py embed` |
| `device/` | device profiles (`.ini`) |
| `platform/rocknix/` | watchdog for ROCKNIX test devices |
| `platform/sync/` | on-device shell scripts: cloud sync with daybun.com, game start, self-update (+ tests: `python3 platform/sync/test_dgupdate.py`) |
| `web/main.c` | Emscripten adapter (browser build) |
| `examples/hello/` | minimal game: shapes and text only |
| `dg.py` | build tool |

## Not included

This repository is the engine only. It does **not** contain the daybun games, the daybun launcher shell
(`games/daybun`), any graphics, sounds or fonts, the asset and level tools, the studio/editor, or the docs.
Some `dg.py` commands therefore expect folders that are not here and only work inside the daybun monorepo:
`dev` (default game), `package`, `deploy` (needs `tools/miyoo_ssh.py`), `pack`, `check levels`, `check modules`.
The browser build scripts (`web/build.py`) are not included either: they build the website player together with the games.
Comments sometimes point to `docs/…` files that are not part of this repository.

## License

MIT, see [LICENSE](LICENSE). Third-party components: see [THIRD_PARTY.md](THIRD_PARTY.md).
