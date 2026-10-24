# smol2d

## The plan

- Small framework for doing 2D GFX on Linux using DRM/KMS or FBDEV (Amiga etc), i.e. no wayland shenanigans
- SDL backend for easier development/testing.
- Pull in smolinput and smolalsa to do input and sound too.

## Colourspaces

A session is one of `SMOL2D_CS_C8` (indexed, a palette), `SMOL2D_CS_RGB565`,
`SMOL2D_CS_ARGB8888`, `SMOL2D_CS_ARGB4444` or `SMOL2D_CS_ARGB1555` throughout:
the backbuffer, every texture, the pixels given to `smol2d_tex_load()` and the
key given to `smol2d_tex_setkey()` are all in it. See the top of
`include/smol2d.h` for what a pixel is in each.

The colourspaces with alpha are for a layer the display composes over
something else - a menu over a game. A `struct smol2d_colour` is opaque
unless its `transparency` says otherwise (`SMOL2D_COLOUR_NONE` is nothing at
all, `smol2d_colour_argb()` takes an alpha), so clearing an overlay to
see-through is `smol2d_tex_clear(be, backbuffer, &none)`. Blits carry alpha
across rather than blending with it; the display does the composing.

## The DRM backend on a SigmaStar

The DRM backend draws true colour through the SoC's 2D engine (the GE) with
libge, and does everything on the CPU where it cannot: no device, an indexed
session, a surface the engine cannot reach. It says which at open. libge is
expected next door (`../libge`) or wherever `LIBGEDIR` says; without it the
backend is the software paths.

    SMOL2D_ROTATE=180         the panel is upside down, turn the frame round
    SMOL2D_NOGE=1             software only, for comparing
    SMOL2D_GE_MIN_PIXELS=n    fills smaller than n pixels stay on the CPU (4096)

## Keys on the DRM backend

The DRM backend reads a Linux input device through smolinput (a submodule),
and `smol2d_getkey()` hands out the few keys a game names. Without a keyboard
it says nothing happened, so a demo that only watches the clock still runs.

    SMOL2D_KEYBOARD=/dev/input/eventN  the device to read, else the best one found
    SMOL2D_DRM_CARD=/dev/dri/cardN     the card to draw on
    SMOL_SEAT=<dir>                    a seat (smolutils): the card and the
                                       keyboard are looked for in there first

## Drawing into somebody else's surface

Only one process can be DRM master. When a daemon owns the display it can
hand an app one of its buffers instead, and the app draws into that: no
mastering, no modeset, no flip, `smol2d_present()` is the pass that gets the
frame into the surface. An app needs no change; the owner sets

    SMOL2D_SURFACE_FD=<n>                     an inherited dma-buf fd
    SMOL2D_SURFACE=<w>x<h>:<fourcc>:<stride>  e.g. 640x480:RG16:1280

before exec, and `smol2d_init()` takes that route. The surface's fourcc has
to be what the session can be presented into: RG16 for RGB565 (and for C8,
palette applied on the way), AR24 or XR24 for ARGB8888, AR12 for ARGB4444,
AR15 for ARGB1555, `C8  ` for C8. The
GE and rotation work as they do when owning the display; the card is still
opened, without mastering, so textures can live where the engine reaches.
`smol2d_init_surfaces()` is the same thing from code. Single buffered for
now, so a frame may tear.

## Watching a frame get built

The SDL backend can open a second window showing how a frame is drawn: the
screen as it stands on the left, and on the right what the frame changed, in
the colours it put down, marked up with what it cost.

    SMOL2D_SHOW=1           keep up with the app, a look at each finished frame
    SMOL2D_SHOW=step        stop after every drawing call
    SMOL2D_SHOW=step:16     stop every 16 drawing calls
    SMOL2D_SHOW_DELAY=<ms>  how long to hold each stop, 60 by default

    yellow  what each op went over
    cyan    the same, for an op that went through a mask
    red     the damage, as the drm backend would work it out and report it

The three are rarely the same size, which is the point of showing them: a fill
through a mask goes over the whole clip, changes a handful of pixels, and gets
reported as damage covering everything.

Space pauses, the right arrow takes one step, d and o turn the damage and op
boxes off and on. None of those reach the app.

Stepping through a frame takes far longer than the frame is meant to last, so
while show is on the app is given one frame period per frame it presents rather
than the time of day, and draws what it would have drawn running at speed.
