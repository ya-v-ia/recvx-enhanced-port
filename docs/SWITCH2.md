# Nintendo Switch 2

A native Switch 2 build of the port: the [ounce devkit](https://github.com/ouncebrew/ounce-devkit)
(libounce in libnx's place) and [drako3d](https://github.com/ouncebrew/drako3d) for the GPU.

**State:** it compiles, links and packs into an NRO, and all shaders compile for the console's GPU.
It runs at full speed on a console.

## Build

With Docker (Git Bash on Windows):

```sh
git -c core.autocrlf=false clone https://github.com/ouncebrew/ounce-devkit
docker build -t ounce-devkit ounce-devkit
docker build -t recvx-switch2 -f docker/switch2.Dockerfile docker
bash scripts/build-switch2.sh
```

Output: `build-switch2/pc/recvx.nro`. The image needs to be built once; it holds drako3d and its shader
compiler uam2 at fixed commits. Without Docker the same script runs wherever `$DEVKITPRO` has libounce,
drako3d (in `libounce/`) and `switch-sdl2`, `switch-sdl2_image`, with `uam2`, `python3` and a host C compiler in `PATH`.

Install it as on the Switch: the NRO and your own disc image in `sdmc:/switch/recvx/`, started from the
homebrew menu with full memory (over a game, not the album).

To leave: **L3 + R3**, then **Quit to hbmenu** at the bottom (A twice), or **EXIT GAME** on the title menu.

## How it differs from the Switch build

| File | What it does |
|---|---|
| `pc/switch/gl_drako.c` | the OpenGL 3.3 subset `gs_gl.c` uses, on drako3d; and the EGL that SDL2 calls |
| `pc/switch/imgui_drako.cpp` | Dear ImGui's renderer (in place of `imgui_impl_opengl3`) |
| `pc/src/gs/gs_shaders.h` | the renderer's GLSL, shared by the game and the shader build |
| `pc/tools/dump_shaders.c` | build step: writes every program out as the game composes it |
| `pc/tools/dksh_shaders.py` | build step: converts them for uam2, compiles them and embeds the result |

The console has no shader compiler here. `gl_drako.c` looks each program up by the hash of its GLSL, so a
change to a shader needs nothing but a rebuild, but a **new** program must be added to `dump_shaders.c`.
If one is missing the game stops at start and the log says `no compiled program`.

**120 Hz:** the port asks for it at start and uses it where the system allows it, which is the console's own
screen; a TV stays at 60 Hz. The game itself runs at 30 frames a second, so turn on **Display-rate frames**
(Settings, Display) for in-between images, and leave the **Frame rate limit** off. The log says
`gl_drako: display at 120 Hz` when the screen has changed.

Other differences: a 1080p window (720p on the Switch), and first-start settings of 2x internal
resolution, SMAA, 8x anisotropic filtering and the effects on.

## Debugging

`sdmc:/switch/recvx/recvx.log` has drako3d's messages. For a first run or a GPU error, use drako3d's
checking library, which names the wrong call instead of faulting:

```sh
bash scripts/build-switch2.sh -DRECVX_DRAKO_DEBUG=ON     # ... =OFF to go back: the build folder remembers it
```

For a speed problem, put the line `RECVX_GPU_TIME=1` into `sdmc:/switch/recvx/env.txt` and use the normal
NRO (the checking one is slower). The log then gets two lines every few seconds: `prof:`, where the game
frame's time goes (33.4 ms is full speed; `logic`, `vu0`, `vu1`, `gif`, `queue` and `wait` add up to it on the
game's thread, the `r_` ones are the render thread's), and `gl_drako:`, what the graphics layer did. The
GPU's own times are missing (no timer queries). HDR output is not available.
