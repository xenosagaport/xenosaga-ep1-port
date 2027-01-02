# Episode I on the PS4 (OpenOrbis homebrew)

For playing it, see the
[PS4 guide](https://github.com/xenosagaport/xenosaga-trilogy-port/blob/main/docs/ps4.md)
(installing, settings, HD textures). This page is for building it.

Needed besides what the Linux 64-bit build needs (`pc/README.md`): the
[OpenOrbis toolchain](https://github.com/OpenOrbis/OpenOrbis-PS4-Toolchain)
(`OO_PS4_TOOLCHAIN`), SDL2's headers (`PS4_SDL_HEADERS`; headers only, no SDL is
linked), clang, lld and .NET 8 or newer. Never the leaked official SDK.

    python3 pc/ps4/build.py          # build-ps4/Xenosaga1-PS4.pkg
    python3 pc/ps4/build.py --tty    # the log goes to an emulator's console

| | |
|---|---|
| `pc/ps4/loader/` | the program the PS4 starts: start screen and settings (`setup.c`), disc list (`pick.c`), the part of OpenGL the renderer uses, on the graphics chip (`gl.c`), window, sound and pad (`sdl.c`) |
| `pc/ps4/image/` | the game and `pc/src`, at a fixed address, because game pointers are 32 bits |
| `pc/ps4/gpu/` | the renderer's shaders for the chip, translated ahead of time: after a change to one, run `shaders.py` again (its first lines say how) |
| `pc/ps4/probe/` | small test programs for a console |

Sharpness 4x to 6x is meant for the PS4 Pro and has not run on one. The package
says it is made for the Pro (`ATTRIBUTE` 0x800000 in `param.sfo`), so a Pro gives
it its full graphics chip; pictures keep the normal PS4's layouts there.

Checks that no emulator does for you: compressed textures must be in tiles (see
`hd-textures.md`), and the chip stops for good on a bad command. `ep1.ini` in
`/data/xenosaga` sets any `XENO_...` variable and goes before the settings.
