# Xenosaga Episode I – PC port (source)

> **This is not the Xenosaga Episode I decompilation.** It is a native PC port
> built **on top of** the decompilation by **[OpokXeno](https://github.com/OpokXeno)**
> and its contributors: **https://github.com/OpokXeno/xsg-i-decomp**.
> All credit for the decompiled game code goes to them. Please send
> decompilation questions and contributions there, not here.

> **This branch (`ps4`)** is the source of the homebrew PS4 version: the PC port
> plus `pc/ps4/` and the changes it needed in `pc/`. Building it:
> [pc/docs/ps4.md](pc/docs/ps4.md). Playing it:
> [PS4 guide](https://github.com/xenosagaport/xenosaga-trilogy-port/blob/main/docs/ps4.md).

The history of this repository is the decompilation's own history (unchanged,
with its original authors), followed by the commits that add the PC port:
`pc/` (the PC layer: renderer, audio, input, movies, Event Theatre, launcher),
`xmod/` (options such as difficulty and battle speed) and small hooks in
`src/`. `git diff 6e222e2` shows everything the port adds.

The decompilation's original README is kept as [README-decomp.md](README-decomp.md).
The port's own documentation is in [pc/README.md](pc/README.md).

**No game data is included.** You need your own legally obtained NTSC-U disc;
the parts of the game the port needs are read from it at start-up.

**Built with AI.** The port was written with AI assistance (Claude, by
Anthropic, through Claude Code). The decompilation is also developed with AI
assistance.

Ready-to-play Linux builds (one launcher for Episode I, II and III) are at
https://github.com/xenosagaport/xenosaga-trilogy-port. The source of the other
ports: [Episode II](https://github.com/xenosagaport/xenosaga-ep2-port),
[Episode III](https://github.com/xenosagaport/xenosaga-ep3-port).

## License

The PC port's own code is free software: you can redistribute it and/or modify
it under the terms of the **GNU General Public License, version 3 or (at your
option) any later version**. See [LICENSE](LICENSE). Copyright (C) 2026-2027
xenosagaport. This covers:

- everything under `pc/` and `xmod/`, and `tools/mod/`;
- the PC port's additions and changes to `src/` (the hooks added in the port
  commit; see `git diff 6e222e2`).

Not covered by this licence:

- **The decompilation itself** (everything from the OpokXeno history up to
  commit 6e222e2): it has no licence file of its own and remains its authors'.
  Ask them about using it.
- Third-party files with their own licences: `pc/third_party/libchdr`
  (BSD-3-Clause, with its decoders' own licences in its `deps/`), `pc/src/stb_image.h` (public
  domain / MIT), the Noto Sans glyphs in `pc/src/pc_theatre_font.inc` and the
  launcher font (SIL Open Font License 1.1).
- Xenosaga itself, its game data and its trademarks.

Xenosaga is a trademark of Bandai Namco Entertainment; the games' rights
belong to their owners. This is an unofficial fan project.
