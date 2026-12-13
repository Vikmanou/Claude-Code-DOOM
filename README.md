# Claude-Code-DOOM

A Claude Code plugin that adds a `/doom` slash command and runs DOOM inside the TUI itself rather than in a separate window or tmux popup. Hit `Esc` and you are straight back at your prompt.

It uses [`doomgeneric`](https://github.com/ozkl/doomgeneric) (based on Chocolate Doom) for the engine, so gameplay, physics, savegames, automap, and cheat codes behave like the 1993 original. By default the installer grabs [Freedoom](https://freedoom.github.io/) (BSD licensed) so there is nothing copyrighted in the repo. If you own `doom.wad` or `doom2.wad`, drop it in `~/.local/share/cc-doom/wad/` and it will load instead.

## How it works

DOOM renders to a 320x200 buffer at 35 FPS and streams frames over stdout to the plugin. On the plugin side, reading stdout is decoupled from `$.ui.blit()` so a slow terminal repaint drops stale frames instead of stalling the engine.

For display, there are two paths:

- Standard terminals (Ptyxis, GNOME Console, Alacritty, tmux, SSH) use Claude Code's `<Raster>` grid. Each cell samples an 8x8 area of the sharpened framebuffer and picks the lowest-error match across 27 solid Unicode block glyphs (`U+2580..U+259F`). Because Claude Code's raster palette tops out at 1024 color pairs per frame, the encoder caps frames at 1020 pairs and weights the bottom HUD rows higher so health and ammo numbers stay readable. Resolution depends on how many character cells fit in your window; maximizing the terminal or zooming the font out a couple notches makes a huge difference.
- Terminals that support pixel graphics in Claude Code (Kitty, Ghostty, iTerm2 3.5+) switch automatically to `<Image>` mode and pass 320x200 RGB24 frames through `/dev/shm`. If a blit is rejected, it falls back to `<Raster>`.

Sound runs on a background thread in C (`engine/cc_sound.c`): a 16-channel stereo mixer for DOOM's DMX sound effects and a small 24-voice FM/percussion synth for MUS tracks. It loads `libpulse-simple.so.0` at runtime with `dlopen` (works with PipeWire and PulseAudio without needing audio `-dev` packages) and stays quiet if no audio server is running.

## Install

Tested on Linux. You need `git`, `gcc`, `make`, `curl`, `unzip`, and Claude Code.

```bash
git clone https://github.com/Vikmanou/Claude-Code-DOOM.git
cd Claude-Code-DOOM
./install.sh
```

The script clones `doomgeneric`, applies the small patch in `engine/doomgeneric.patch`, compiles `cc-doom` into `~/.local/share/cc-doom/`, downloads Freedoom 0.13.0, and installs the plugin into `~/.claude/skills/cc-doom`.

Start a new Claude Code session and run:

```
/doom
```

You can also pass `/doom 2` for Freedoom Phase 2, or `/doom /path/to/your.wad` to load a specific IWAD.

## Controls

| Key | Action |
| --- | --- |
| `Arrows` / `WASD` | Move, turn, strafe (`,` and `.` also strafe) |
| `Shift` / `r` | Run / toggle always-run |
| `Space` / `f` | Fire |
| `e` | Use / open doors / flip switches |
| `1`-`7` | Switch weapons |
| `m` | Toggle automap (`-`/`=` zoom, `f` follow, `g` grid) |
| `q` / `` ` `` | Open or close the DOOM menu (`F2` save, `F3` load, `F4` sound, `F6` quicksave, `F9` quickload) |
| `g` | Cycle gamma brightness (0-4) |
| `x` | Mute or unmute audio |
| `v` | Toggle 4:3 CRT ratio vs full width |
| `p` | Pause |
| `Esc` | Close DOOM and return to Claude Code |

Classic cheats (`iddqd`, `idkfa`, `idclip`, `iddt`, `idclev`) and typed savegame names both work.

## Repo layout

```
Claude-Code-DOOM/
├── .claude-plugin/plugin.json   plugin manifest
├── hooks/
│   ├── hooks.json
│   ├── register.tsx             pane lifecycle, /doom command, frame blitter
│   └── keys.tsx                 fullscreen keyboard capture module
├── engine/
│   ├── doomgeneric_cc.c         35 FPS pipe backend, block encoder, input mapping
│   ├── cc_sound.c               stereo DMX SFX mixer + MUS synth
│   ├── Makefile.cc
│   └── doomgeneric.patch        two small fixes for upstream doomgeneric
├── tests/doom.test.tsx          plugin integration test (`claude plugin test`)
└── install.sh
```

## License

Code in this repo is under GPL-2.0-or-later (see [LICENSE](./LICENSE)), matching `doomgeneric` and Chocolate Doom. Freedoom WADs fetched by `install.sh` are BSD-3-Clause.
