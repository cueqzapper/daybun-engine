# Third-party components

Included in this repository:

| Component | License | Where |
|---|---|---|
| Mozilla CA certificate bundle, as distributed by curl (`cacert.pem`) | MPL-2.0 | `platform/sync/cacert.pem` (root certificates for HTTPS on devices without their own) |

Downloaded by `python dg.py setup` (pinned URL + SHA-256, not stored in this repository):

| Component | License | Use |
|---|---|---|
| [Lua 5.4.9](https://www.lua.org/) | MIT | scripting language, compiled into the engine |
| [SDL 2.32](https://www.libsdl.org/) (headers, Windows DLL) | zlib | window, input, audio |
| [stb_image.h](https://github.com/nothings/stb) (commit in `third_party/stb/COMMIT`) | MIT or Public Domain | PNG loading |
| [Zig 0.16](https://ziglang.org/) | MIT | compiler / cross-compiler toolchain (build time only) |
| `libSDL2-2.0.so.0` from [Onion OS](https://github.com/OnionUI/Onion) | zlib (SDL2) | link target for the Miyoo build; shipped with Miyoo app packages |

On Linux desktops and on the RG35XX the system SDL2 is used.
