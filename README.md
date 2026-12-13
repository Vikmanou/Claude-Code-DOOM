# Claude-Code-DOOM

Play authentic **35 FPS DOOM** natively inside **Claude Code** with a single `/doom` command — zero external windows, pure terminal rendering, and live retro audio.

Built on [`doomgeneric`](https://github.com/ozkl/doomgeneric) (Chocolate Doom, GPL-2.0) for faithful 1993 DOOM gameplay, physics, savegames, automap, and cheat codes, paired with open-source **Freedoom** (BSD-3-Clause) assets.

## Features

- **Native Claude Code Plugin**: Runs directly inside a full-terminal Claude Code pane (`<Raster>` / `<Image>`) — press `Esc` and you're immediately back at your prompt.
- **Smooth 35 FPS**: Native 320×200 framebuffer (`-O3`), decoupled stdout drain + latest-frame blitting, and idle frame deduplication.
- **High-Detail Terminal Graphics**:
  - **Universal `<Raster>` mode** (GNOME Console/Ptyxis, Alacritty, Konsole, tmux, SSH): 8×8 subpixel sampling + 4-neighbor unsharp mask + Ward least-squares matching across 27 solid Unicode block elements (`U+2580..U+259F`), with HUD-prioritized `<= 1020` color-pair palette budgeting so colors never wash out.
  - **Zero-Copy `<Image>` pixel mode** (Kitty, Ghostty, iTerm2 3.5+): Automatically streams 320×200 RGB24 frames through `/dev/shm` with automatic fallback to `<Raster>`.
- **Pure-C Audio (Zero `-dev` Dependencies)**: 16-channel stereo DMX PCM sound effects mixer + 24-voice DOOM MUS FM/percussion synthesizer via `dlopen("libpulse-simple.so.0")` (works natively with PipeWire / PulseAudio and degrades silently if headless).
- **100% Open Source**: Uses Chocolate Doom (`doomgeneric`, GPL-2.0) + Freedoom Phase 1 & 2 (BSD-3-Clause). Drop your own legally owned `doom.wad` / `doom2.wad` into `~/.local/share/cc-doom/wad/` to load original commercial IWADs automatically.

## Install (Linux)

Requires `git`, `gcc`, `make`, `curl`, `unzip`, and Claude Code with plugin support.

```bash
git clone https://github.com/Vikmanou/Claude-Code-DOOM.git
cd Claude-Code-DOOM
./install.sh
```

Then open Claude Code in any directory and run:

```
/doom
```

*(Optional: `/doom 2` launches Freedoom Phase 2, or `/doom /path/to/doom.wad` loads a custom IWAD.)*

## Controls

| Key | Action |
| --- | --- |
| `Arrows` / `WASD` | Move, turn, strafe (`,` and `.` also strafe) |
| `Shift` / `r` | Run / toggle Always-Run |
| `Space` / `f` | Fire |
| `e` | Use / open doors / flip switches |
| `1`–`7` | Select weapons |
| `m` | Toggle Automap (`-`/`=` zoom, `f` follow, `g` grid) |
| `q` / `` ` `` | Open/close DOOM menu (`F2` save, `F3` load, `F4` sound, `F6` quicksave, `F9` quickload) |
| `g` | Cycle DOOM gamma brightness (0–4) |
| `x` | Toggle audio mute |
| `v` | Toggle original 4:3 CRT vs full-width aspect ratio |
| `p` | Pause |
| `Esc` | Close DOOM cleanly and return to Claude Code |

All classic DOOM cheat codes (`iddqd`, `idkfa`, `idclip`, `iddt`, `idclev`, etc.) and custom savegame names work in-game.

## Architecture

```
Claude Code TUI
  └── hooks/register.tsx + hooks/keys.tsx (ClientModule)
        ├── stdin  ──► K <key> <shift> | S <cols> <rows> | M <mode> | Q
        └── stdout ◄── F <cols> <rows> <base64>  (Raster: 8x8 Ward blocks)
                       I /dev/shm/... <w> <h>    (Image: Kitty/Ghostty RGB24)
        │
  ~/.local/share/cc-doom/cc-doom
        ├── engine/doomgeneric_cc.c  (35 FPS pipe backend + Ward renderer + context-aware input)
        ├── engine/cc_sound.c        (16-ch stereo DMX SFX + 24-voice MUS synth)
        └── ozkl/doomgeneric         (Chocolate Doom engine, GPL-2.0)
```

## License

Code in this repository is licensed under **GPL-2.0-or-later** (see [LICENSE](./LICENSE)), matching `doomgeneric` / Chocolate Doom. Freedoom WADs downloaded by `install.sh` are licensed under **BSD-3-Clause**.
