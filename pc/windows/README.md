# Windows build

`build-win/xenosaga-game.exe` is the same game as `build-pc/xenosaga`, from the
same sources, cross-compiled on Linux. 32-bit, Windows 10 1903 or newer.
The exe holds no game data: like on Linux, the retail pieces are read from the
player's disc at start-up.

```
export SDL2_MINGW=.../SDL2-2.32.10      # SDL2-devel-*-mingw.tar.gz, unpacked
python3 pc/configure.py --target win32
ninja -f build-win/build.ninja
```

At run time it needs `SDL2.dll`, `ffmpeg.exe` and `ffprobe.exe` next to it and
reads the same environment variables as on Linux. The trilogy repository packs
it with the launcher (`windows/make_zip.sh` there); `pc/windows/make_zip.sh`
packs the Episode I-only launcher.

## How it works

**The game's code is the Linux build's.** The host's `gcc -m32` compiles the game's
C to ELF objects as always, so the machine code is the same. `objcopy`
gives the symbols the `_` MinGW expects, and GNU ld links the ELF objects into
the PE file directly (rule `elf2win`). Two things to keep in mind:

- The merge flags of `.rodata.cst*` have to go: ld merges such sections when it
  writes a PE file but does not adjust the references.
- The two compilers return small structs differently (who pops the hidden
  pointer). No function shared by game and platform code does that today.

Only `pc/src` is compiled by `i686-w64-mingw32-gcc`, with
`pc/include/win32/pc_win32.h` in front of every file.

**Memory.** The PS2's address windows are sections of the program
(`pc/tools/win32_ld.py`): the image starts at 0xF0000, EE RAM is the section
`.eeram` at 0x00100000, the registers `.hwreg` at 0x10000000. Nothing else can take
those addresses, because the image is mapped before any DLL. Windows accepts no
holes between sections (Wine does), so the space between is filled with `.gap*`
sections without access. The scratchpad at 0x70000000 is a `VirtualAlloc`; if a DLL
got there first, the program starts itself again and reserves it before the
DLLs load.

**The rest**, by file:

| Linux | Windows | Where |
| --- | --- | --- |
| `ucontext` | fibers | `pc_win32.c`, `include/win32/ucontext.h` |
| `SIGFPE`, `SIGSEGV` (PS2 float rules, unaligned moves) | vectored exception handler | `pc_fpu.c` |
| futex | `WaitOnAddress` | `pc_gs.c` |
| `fork` + `exec` + pipes for ffmpeg | `CreateProcess` with exactly the pipe handles; descriptor 3 through `lpReserved2` | `pc_proc.c` (both systems) |
| `memfd` | a temporary file | `pc_proc.c` |
| `nanosleep` | high-resolution waitable timer | `pc_win32.c` |

Windows enters our functions with a stack aligned to 4 bytes: anything it calls
(threads, fibers, handlers) is marked `PC_HOST_CALLED`.

## Tested

Windows 11 in a virtual machine: start, title screen, new game, movies with
sound, fullscreen, loading and saving (the saves work on Linux too), software
renderer. The OpenGL renderer in a window: Wine on an AMD card.

Not tested yet: OpenGL with the Windows drivers of NVIDIA, AMD and Intel,
controllers, language packs, HD textures.
