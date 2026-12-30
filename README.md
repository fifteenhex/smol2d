# smol2d

## The plan

- Small framework for doing 2D GFX on Linux using DRM/KMS or FBDEV (Amiga etc), i.e. no wayland shenanigans
- SDL backend for easier development/testing.
- Pull in smolinput and smolalsa to do input and sound too.

## Backends

A program is written against `include/smol2d.h` and linked with one backend:

| library         | draws on                                        | needs                           |
| --------------- | ----------------------------------------------- | ------------------------------- |
| `libsmol2ddrm`  | DRM/KMS, or a dma-buf another process scans out | smoldrm, smolinput (submodules) |
| `libsmol2dsdl`  | an SDL3 window                                  | `libsdl3-dev`                   |
| `libsmol2dvnc`  | a VNC socket                                    | smolrfb (submodule)             |
| `libsmol2dnvda` | a GeForce 6/7, scaling on the card; C8 only     | smolnvda (`SMOLNVDA=`)          |

`include/smol2d.h` is the API and its documentation. The software drawing
paths are inlines in that header, so every backend draws the same pixels.

Colourspaces: `SMOL2D_CS_C8` (indexed), `RGB565`, `ARGB8888`, `ARGB4444` and
`ARGB1555`. A session uses one throughout: backbuffer, textures, loaded pixels
and colour keys.

## Building

    git submodule update --init smoldrm smolinput smolrfb libge
    make                    # backends and demos
    make test               # tests/, no display needed

Options:

- `NOLIBCDIR=<linux>/tools/include/nolibc`: also build `libsmol2ddrm_nolibc.a`
  and the nolibc demos (v6.16 or later; CI uses v7.4).
- `CROSS_COMPILER=m68k-linux-gnu-`: cross compile; `UAPIDIR=` for the
  target's kernel headers under nolibc.
- `LIBGEDIR=`: libge for the SigmaStar GE, if not the `libge` submodule or
  `../libge`. Without it the DRM backend draws in software.
- `SMOLRFBDIR=`: smolrfb, if not the submodule. Without it there is no VNC
  backend.
- `WERROR=1`, `EXTRA_CFLAGS=`: as CI uses them.

The nvda backend is built on its own: `make -C libsmol2dnvda SMOLNVDA=<smolnvda>`.

## Environment

DRM backend (and nvda where marked):

| variable                                       | effect                                                                                               |
| ---------------------------------------------- | ---------------------------------------------------------------------------------------------------- |
| `SMOL2D_DRM_CARD=/dev/dri/cardN`               | the card (drm, nvda)                                                                                 |
| `SMOL2D_MODE=WxH[@Hz]`                         | a mode other than the preferred one; without a rate the highest wins (`SMOL2D_DRM_MODE` is the same) |
| `SMOL2D_KEYBOARD=/dev/input/eventN`            | the keyboard, else the best one found (drm, nvda)                                                    |
| `SMOL_SEAT=<dir>`                              | a smolutils seat: the card and keyboard are looked for there first                                   |
| `SMOL2D_ROTATE=180`                            | the panel is upside down                                                                             |
| `SMOL2D_C8=emulated\|packed`                   | what a C8 session becomes: C8 expanded on the CPU, or packed for a host that expands it              |
| `SMOL2D_NOGE=1`                                | do not use the SigmaStar GE                                                                          |
| `SMOL2D_GE_MIN_PIXELS=n`                       | fills smaller than this stay on the CPU (4096)                                                       |
| `SMOL2D_VEU=1`                                 | stretch with the SH-Mobile VEU rather than the CPU                                                   |
| `SMOL2D_SURFACE*`                              | draw into another process's buffers, see below                                                       |
| `SMOL2D_DRM_NOFLIP=1`, `SMOL2D_DRM_NOVBLANK=1` | debugging: no page flips, no vblank wait                                                             |
| `SMOL2D_DRM_VERBOSE=1`, `SMOL2D_STAMP=1`       | debugging: say more at open, time every frame                                                        |

Other backends:

| variable                      | effect                                                                    |
| ----------------------------- | ------------------------------------------------------------------------- |
| `SMOL2D_SDL_SIZE=WxH`         | the window size (sdl)                                                     |
| `SMOL2D_SHOW=1\|step\|step:N` | the frame inspector, see below (sdl)                                      |
| `SMOL2D_SHOW_DELAY=ms`        | how long the inspector holds each stop (60)                               |
| `SMOL2D_VNC=port`             | listen there (5900)                                                       |
| `SMOL2D_VNC_BIND=addr`        | on that address (127.0.0.1)                                               |
| `SMOL2D_VNC_SIZE=WxH`         | the first size (640x480)                                                  |
| `SMOL2D_VNC_NAME=name`        | the viewers' title                                                        |
| `SMOL2D_NVDA_CHECK=1`         | check every scanned-out pixel against the expected scaling (slow)         |
| `SMOL2D_NVDA_SHOT=path`       | save a frame as PPM; `_SHOT_AT=n` which frame, `_SHOT_EVERY=n` keep going |

## Drawing into another process's buffers

When a daemon owns the display, it can hand a program dma-buf fds instead and
the DRM backend draws into those, with no modeset and no DRM master. The
program needs no change; the owner sets, before exec:

    SMOL2D_SURFACE_FD=<fd>                    one buffer (frames tear)
    SMOL2D_SURFACE_FDS=<fd>,<fd>[,...]        a ring of up to four
    SMOL2D_SURFACE=<w>x<h>:<fourcc>:<stride>  e.g. 640x480:RG16:1280
    SMOL2D_SURFACE_SHOW=<topic>               smolbus topic: this buffer is finished
    SMOL2D_SURFACE_PANEL=<topic>              smolbus topic: this buffer is on the panel

The fourcc must be one the session can be presented into: RG16 for RGB565 or
C8, AR24 or XR24 for ARGB8888, AR12 for ARGB4444, AR15 for ARGB1555, `C8  `
for C8. A ring needs a build with smolbus (`SMOL2D_HAVE_SMOLBUS`) and the two
topics; without them only the first buffer is used.
`smol2d_init_surfaces()` does the same from code, and `smol2d_park()` puts the
panel back on the first buffer for a program that does not know about rings.

## The SDL frame inspector

`SMOL2D_SHOW` opens a second window: the screen on the left, and on the right
what the frame changed, with each op's area (yellow, cyan if masked) and the
damage the DRM backend would report (red). `SMOL2D_SHOW=step` stops after
every drawing call, `step:N` every N. In that window, space pauses, the right
arrow steps, d and o toggle the damage and op boxes. While it is on, the
program's clock advances one frame period per presented frame.

## Events, sound, size and the pointer

`smol2d_getevent()` (every key as an X keysym and a Linux key code, and the
pointer), `smol2d_poll()`, `smol2d_resize()`, `smol2d_pointer()` and
`smol2d_audio_*()` are for programs that pass input on, such as an emulator.
`smol2d_getkey()` is the simple version: the few keys a game names.

| backend | events           | resize            | pointer      | sound                |
| ------- | ---------------- | ----------------- | ------------ | -------------------- |
| drm     | keys (smolinput) | no                | no           | no                   |
| sdl     | keys, pointer    | yes, the window   | grab, cursor | SDL audio stream     |
| vnc     | keys, pointer    | yes (DesktopSize) | grab, cursor | QEMU audio extension |
| nvda    | keys (smolinput) | no                | no           | no                   |

Compositing an ARGB layer on the CPU, for a display without layers:
`smol2d_px_over()`, `smol2d_px_fill_over()` and `smol2d_a8_over()`.
