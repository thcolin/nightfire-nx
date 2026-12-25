<div align="center">

# nightfire-nx

**007: Nightfire (Xbox, 2002) running natively on the Nintendo Switch.**

The game's own code, translated from x86 to C ahead of time and compiled for the Switch.
No CPU is emulated; the Xbox's system, sound and graphics are rebuilt around that code.

![Switch](https://img.shields.io/badge/Nintendo%20Switch-homebrew-E60012?logo=nintendoswitch&logoColor=white)
![OpenGL](https://img.shields.io/badge/OpenGL-4.1-5586A4?logo=opengl&logoColor=white)
![Status](https://img.shields.io/badge/status-early%2C%20playable-yellow)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue)](LICENSE)

<img src="docs/images/exchange.webp" alt="The Exchange, first view of the castle under the snow, at 24 frames per second" width="640">

[Status](#status) · [Performance](#performance) · [Build it](#build-it) · [Install](#install-on-the-switch) · [Controls](#controls) · [Settings](#settings) · [Credits](#credits)

</div>

> [!IMPORTANT]
> **No game data is included, and no ready-made `.nro` either.** An `.nro` holds code made from the game, so you
> build it from your own Xbox disc. Please don't ask for game files or built files in the issues.

| Title | Paris, the car | The Exchange, the party |
|:---:|:---:|:---:|
| ![Title screen, in French](docs/images/title.webp) | ![Driving through Paris](docs/images/paris-chase.webp) | ![Inside the castle](docs/images/party.webp) |

All pictures are captures from the console, frame counter included.

## Status

| | |
|---|---|
| Intro movies, title, menus | ✅ |
| Mission 1, Paris: shooting from the helicopter, then the car | ✅ played on the console |
| Mission 2, The Exchange | ✅ played on the console |
| Later missions | ❔ each part played for a minute in the Linux build, not tried on the console |
| Profiles: create, save, load after a restart | ✅ |
| Saving after a finished mission | ✅ in the Linux build: written, then read after a restart |
| Split-screen multiplayer | ❔ 1 to 4 players, the eight maps and the twelve modes in the Linux build, not tried on the console |
| Docked mode | ❔ never measured. Output is 1080p if the console is docked when the game starts |

Known problems:

- The missions on foot, the menus and the split screen slow down with the frame rate. The game takes one step of
  1/50 s per frame, so at 24 fps The Exchange plays at about half speed. `NF_CATCH_UP=2` (see [Settings](#settings))
  is there to fix it, and still has to be tried on a console. The driving missions keep their speed.
- Small white dots around the trees in Paris. They may be in the original game.
- Shaders are compiled again at every start, about 2.5 s in total on the way to Paris, in short pauses. The
  cache folder stays empty: the Switch's OpenGL driver does not give compiled programs back.
- The whole Paris mission is a second program on the disc, `Driving.xbe`. The port restarts itself to go from one
  program to the other, and this only works when the game is started from the HOME menu (see
  [Install](#install-on-the-switch)).

## Performance

Measured on a Switch in handheld mode, on 23 December 2026. [sys-clk](https://github.com/retronx-team/sys-clk) was
set to CPU 1785 MHz and GPU 768 MHz; the clocks really applied were not read back. Menus run at the disc's 50 Hz.

| Scene | Average fps |
|---|---|
| Paris, shooting | 31 |
| Paris, car moving | 30 |
| The Exchange, first view (about 2,000 draws per frame) | 24 |

One thread sets the pace: the one that reads the Xbox GPU's command stream and turns it into OpenGL calls.

## Build it

You need:

- your **European (PAL)** Xbox disc of 007: Nightfire, extracted, for example with
  [extract-xiso](https://github.com/XboxDev/extract-xiso). The port was only tested with this one:

  | File | SHA-1 |
  |---|---|
  | `default.xbe` | `796222e048be3595c323b4c6d9795107132dc4ca` |
  | `Driving.xbe` | `e0c41209d8979fcd03ac3d656be78759006023cb` |

- Python 3.10 or later, `rsync` and Docker, on macOS or Linux. The compiler takes about 1.5 GB of memory per job.

```sh
git clone https://github.com/thcolin/nightfire-nx.git && cd nightfire-nx
ln -s /path/to/extracted/disc game

# 1. Translate the two programs of the disc to C, into gen/ (about a minute each)
python3 -m venv .venv && .venv/bin/pip install capstone
tools/lift.sh main
tools/lift.sh driving

# 2. Compile them for the Switch, into switch_sd/
docker run --rm -u $(id -u):$(id -g) -e HOME=/tmp -v "${PWD}:${PWD}" -w "${PWD}" \
    devkitpro/devkita64 bash switch/build.sh
```

To use less memory, add `-e JOBS=4` right after `docker run`; the default is 6 jobs. With devkitPro (`switch-dev`,
`switch-sdl2`, `switch-mesa`), CMake and Ninja on your machine, `switch/build.sh` runs without Docker.

<details>
<summary><b>On a Mac or on Linux, without a Switch</b></summary>

The same code runs on macOS, with SDL2 and the system's OpenGL. Do step 1 above first, then from the repository:

```sh
brew install cmake ninja pkgconf sdl2 libepoxy openssl
cmake -S . -B build-mac -G Ninja -DCMAKE_BUILD_TYPE=Release && ninja -C build-mac
build-mac/nightfire
```

On Linux x86-64, run the same `cmake` line with `-B build-linux -DCMAKE_C_COMPILER=clang`; `linux/Dockerfile` is an
image with the packages it needs. The game draws with Mesa's EGL, without a display server. Only runs without a window,
`RECOMP_HEADLESS=1 build-linux/nightfire`, have been tested there.

</details>

## Install on the Switch

You need custom firmware ([Atmosphère](https://github.com/Atmosphere-NX/Atmosphere)).

1. Copy `switch_sd/switch/nightfire/` to the SD card, then the extracted disc into its `game/` folder:

   ```
   sdmc:/switch/nightfire/
   ├── nightfire.nro            the main game
   ├── nightfire_driving.nro    the Paris mission, started by the first
   ├── nightfire_env.txt        settings
   ├── nightfire_log.txt        written at each start
   ├── LICENSES.txt
   ├── game/                    your disc: default.xbe, Driving.xbe, eurocom/, ...
   └── .local/                  your saves, made by the game
   ```

2. Add the game to the HOME menu with a **forwarder**: a small title that starts a homebrew as if it were a game, with
   all the console's memory. It must start `sdmc:/switch/nightfire/nightfire.nro`.
   - The port expects the title ID `01FF3030374E0000`. This is the setup it was tested with.
   - [Sphaira](https://github.com/NaGaa95/sphaira) can install a forwarder for an `.nro`, but picks the ID itself.
     Then add the line `NF_HANDOFF=relaunch` to `nightfire_env.txt`. This one has not been tested; tell me if it works.
3. Start the game from its tile on the HOME menu.

From hbmenu, the menus work but a new game stops on the way to Paris.

## Controls

Buttons go by name: A on the Switch is A on the Xbox, as the game's own prompts say.

| Xbox | Switch |
|---|---|
| A, B, X, Y | A, B, X, Y |
| Left and right trigger | ZL, ZR |
| White, Black | L, R |
| Start, Back | +, − |

Split screen takes up to four controllers, and players follow the numbers the console gives them. The Joy-Cons attached to
the console are player 1, and one other controller is player 2. With two other controllers or more, controller 1 and the
attached Joy-Cons are both player 1: four players need four controllers besides the attached Joy-Cons.

During a match, a player whose controller turns off keeps their place: the game pauses and asks for it. Turn it on again and
press +. Another controller can replace it if you turn it on at that moment; one that was already on must be turned off
first. If several are off, turn them on in the order of the players, because the console gives the lowest free number to the
first. In the menus and the missions, players follow the numbers again. None of this has been tried on a console yet.

A tap on **−** also opens the port's own menu, over the game: D-pad to move, A to change, B to close. It shows or hides the
frame counter, and can force the clocks.

## Settings

`nightfire_env.txt` holds one `KEY=VALUE` per line, with what each one does. The ones a player may want:

| Setting | What it does |
|---|---|
| `RECOMP_LANGUAGE` | 1 English, 2 Japanese, 3 German, **4 French (default)**, 5 Spanish, 6 Italian |
| `RECOMP_FPS_OVERLAY=0` | no frame counter |
| `RECOMP_DISPLAY_ASPECT=16:9` | widescreen, see below. Off by default, not tried on a console yet |
| `NF_CATCH_UP=2` | up to 2 game steps per frame, so that the missions on foot keep their speed under 50 fps. Off by default, not tried on a console yet |
| `NF_RECORD=/switch/nightfire/run` | records the game as you play it, menus and driving missions included, in `run.000`, `run.001`..., one file per start of either program. `NF_REPLAY` plays one again, checked step for step in the Linux build. Off by default, not tried on a console yet |
| `RECOMP_PAD_LAYOUT=position` | face buttons placed as on an Xbox pad, not by name |
| `RECOMP_NX_JOYCON=single` | one detached Joy-Con per player, held sideways, with its one stick |
| `RECOMP_RUMBLE=0` | no rumble |

In widescreen you see more of the world on both sides, in the missions and the split screen. The menus and the movies of
the main game stay 4:3, between black bars. On the PC it was tested on, the thread that sets the pace took 1 to 3% longer
per frame in The Exchange and about 12% longer with four players, so expect the missions on foot to slow down a little more.
It does nothing on macOS, where the window is always 4:3.

The clocks are left to sys-clk unless you force them, here or in the − menu.

If something breaks, copy `nightfire_log.txt` from the same folder **before starting the game again**: the next start
overwrites it. Open an [issue](../../issues) with it.

## How it works

1. `tools/lift.sh` disassembles `default.xbe` and `Driving.xbe`, and writes each function as C (`gen/`, never committed).
2. The runtime in `xboxrecomp/` stands in for the Xbox: kernel, files, sound, controllers, and the NV2A, its GPU.
3. `src/nv2a_gl_backend.c` draws the NV2A's work with OpenGL through switch-mesa, shaders included.
4. `src/platform_switch.c` is what is specific to Horizon, the Switch's system: memory, threads, log, clocks, and the restart between the two programs.

| Path | What |
|---|---|
| `src/manual_main.c`, `src/manual_driving.c` | functions of the game rewritten by hand |
| `config/seeds/` | entry points the disassembler cannot find alone |
| `src/record.c`, `tools/record.py` | a game recorded and played again, and where two recordings part |
| `tools/replay.py` | plays a folder of recordings again in the Linux build, and says which went the same |
| `tools/prof_report.py` | reads the console's sampling profiler (`RECOMP_NX_PROFILE=1`) |
| `switch/build.sh` | the Switch build, and the layout of the SD card |

Most rendering shortcuts keep an older, slower path that `RECOMP_GPUBE_SAFE` brings back, one keyword
each: `RECOMP_GPUBE_SAFE=points,map`, or `all`. They are listed in `nightfire_env.txt`, and are the first thing to try
when a picture looks wrong.

## Credits

- [stefredcore/Nightfire-Recomp](https://github.com/stefredcore/Nightfire-Recomp), the Windows port this one starts
  from: the functions rewritten by hand, the entry points and the Direct3D renderer, which the OpenGL one follows.
- [xboxrecomp](https://github.com/sp00nznet/xboxrecomp) by sp00nz, the toolkit, in
  [stefredcore's fork](https://github.com/stefredcore/xboxrecomp). It is vendored here with the changes this port needed.
- [antoxa2584x](https://github.com/antoxa2584x): the Switch layer comes from their
  [FlatOut 2](https://github.com/antoxa2584x/flatout2-sw) and
  [Need for Speed: Underground 2](https://github.com/antoxa2584x/nfsu2-sw) ports.
- [xemu](https://github.com/xemu-project/xemu), for the sound processor's code and for how the NV2A behaves.
- [devkitPro](https://devkitpro.org), libnx and switch-mesa.

## Legal

This is an unofficial fan project, not affiliated with Electronic Arts, Eurocom, Danjaq, MGM or Nintendo. 007: Nightfire
and its characters belong to their owners. The repository holds no game file and no code generated from the game.

The code is under the [MIT License](LICENSE). The part taken from Nightfire-Recomp keeps
[its own notice](LICENSE.nightfire-recomp), and `xboxrecomp/` [its own licences](xboxrecomp/NOTICE), some of it LGPL-2.1.
