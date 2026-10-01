# smol2d

## The plan

- Small framework for doing 2D GFX on Linux using DRM/KMS or FBDEV (Amiga etc), i.e. no wayland shenanigans
- SDL backend for easier development/testing.
- Pull in smolinput and smolalsa to do input and sound too.

## Colourspaces

A session is one of `SMOL2D_CS_C8` (indexed, a palette), `SMOL2D_CS_RGB565`
or `SMOL2D_CS_ARGB8888` throughout: the backbuffer, every texture, the pixels
given to `smol2d_tex_load()` and the key given to `smol2d_tex_setkey()` are all
in it. See the top of `include/smol2d.h` for what a pixel is in each.

## The DRM backend on a SigmaStar

The DRM backend draws true colour through the SoC's 2D engine (the GE) with
libge, and does everything on the CPU where it cannot: no device, an indexed
session, a surface the engine cannot reach. It says which at open. libge is
expected next door (`../libge`) or wherever `LIBGEDIR` says; without it the
backend is the software paths.

    SMOL2D_ROTATE=180         the panel is upside down, turn the frame round
    SMOL2D_NOGE=1             software only, for comparing
    SMOL2D_GE_MIN_PIXELS=n    fills smaller than n pixels stay on the CPU (4096)

## Watching a frame get built

The SDL backend can open a second window showing how a frame is drawn: the
screen as it stands on the left, everything the frame has touched on the right,
in the colours it put down, with the counters underneath.

    SMOL2D_SHOW=1           keep up with the app, a look at each finished frame
    SMOL2D_SHOW=step        stop after every drawing call
    SMOL2D_SHOW=step:16     stop every 16 drawing calls
    SMOL2D_SHOW_DELAY=<ms>  how long to hold each stop, 60 by default

Space pauses and the right arrow takes one step; neither reaches the app.

Stepping through a frame takes far longer than the frame is meant to last, so
while show is on the app is given one frame period per frame it presents rather
than the time of day, and draws what it would have drawn running at speed.
