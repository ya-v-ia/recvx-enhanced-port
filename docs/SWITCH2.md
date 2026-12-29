# Nintendo Switch 2

A native Switch 2 build of the port: the [ounce devkit](https://github.com/ouncebrew/ounce-devkit)
(libounce in libnx's place) and [drako3d](https://github.com/ouncebrew/drako3d) for the GPU.

**State:** it compiles, links and packs into an NRO, and all shaders compile for the console's GPU. The game code
with the Switch branches and the SDL layer has been run on Linux: co-op between two such builds and with the
normal PC build, and leaving the game. This version has not been run on a console yet.

## Build

With Docker (Git Bash on Windows):

```sh
git -c core.autocrlf=false clone https://github.com/ouncebrew/ounce-devkit
docker build -t ounce-devkit ounce-devkit
docker build -t recvx-switch2 -f docker/switch2.Dockerfile docker
bash scripts/build-switch2.sh
```

Output: `build-switch2/pc/recvx-coop.nro`. The image needs to be built once; it holds drako3d and its shader
compiler uam2 at fixed commits. Without Docker the same script runs wherever `$DEVKITPRO` has libounce,
drako3d (in `libounce/`) and `switch-sdl2`, `switch-sdl2_image`, with `uam2`, `python3` and a host C compiler in `PATH`.

## Install and play

1. Copy `recvx-coop.nro` to `sdmc:/switch/recvx-coop/`.
2. Put your own disc image (`.iso` or `.chd`) into the same folder. An image in `sdmc:/switch/recvx/`, the folder of
   the version without co-op, is found too. Settings, saves and logs of the two versions are separate.
3. Start it from the homebrew menu with full memory (over a game, not the album).

**Co-op:** title menu, **MULTIPLAYER**, then **HOST GAME** (it shows a room code) or **JOIN GAME**. The room code is typed
with the controller on the game's character grid. Both players need the same co-op version (protocol 64), on Switch 2
or PC. Room codes go through the project's public co-op server; SETTINGS, CO-OP chooses another one or none. See
[COOP.md](COOP.md).

**To leave:** pause menu, **RETURN TO TITLE**, then **EXIT** on the title menu. It goes back to the homebrew menu.

**Gyro aiming:** on by default while aiming in third or first person; SETTINGS, CONTROLS has the switch and the speed.

## How it differs from the Switch build

| File | What it does |
|---|---|
| `pc/switch/gl_drako.c` | the OpenGL 3.3 subset the renderer uses, on drako3d; and the EGL that SDL2 calls |
| `pc/switch/imgui_drako.cpp` | Dear ImGui's renderer (in place of `imgui_impl_opengl3`) |
| `pc/switch/sdl3compat.c`, `nx_net.c` | SDL3's functions on SDL2, and the network calls libnx lacks |
| `pc/src/gs/gs_shaders.h`, `aa_shaders.h`, `probe_shaders.h` | the renderer's GLSL, shared by the game and the shader build |
| `pc/tools/dump_shaders.c` | build step: writes every program out as the game composes it |
| `pc/tools/dksh_shaders.py` | build step: converts them for uam2, compiles them and embeds the result |

The console has no shader compiler here. `gl_drako.c` looks each program up by the hash of its GLSL, so a
change to a shader needs nothing but a rebuild, but a **new** program must be added to `dump_shaders.c`.
If one is missing the game stops at start and the log says `no compiled program`.

**120 Hz:** the port asks for it at start and uses it where the system allows it, which is the console's own
screen; a TV stays at 60 Hz. The game itself runs at 30 frames a second. For 120 images a second set
**Smoother Motion** to on and **Smoother Motion Rate** to **Display Rate** (SETTINGS, GRAPHICS). The log says
`gl_drako: display at 120 Hz` when the screen has changed.

Other differences: a 1080p window and first-start settings of 2x internal resolution and SMAA. There are no GPU timer
queries, so Dynamic Resolution and Adaptive Smoother Motion do nothing.

## Debugging

`sdmc:/switch/recvx-coop/recvx.log` has drako3d's messages. For a first run or a GPU error, use drako3d's
checking library, which names the wrong call instead of faulting:

```sh
bash scripts/build-switch2.sh -DRECVX_DRAKO_DEBUG=ON     # ... =OFF to go back: the build folder remembers it
```

For a speed problem, put the line `RECVX_GPU_TIME=1` into `sdmc:/switch/recvx-coop/env.txt` and use the normal
NRO (the checking one is slower). The log then gets a `gl_drako:` line every few seconds with what the graphics
layer did.
