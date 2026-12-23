# smol2d

## The plan

- Small framework for doing 2D GFX on Linux using DRM/KMS or FBDEV (Amiga etc), i.e. no wayland shenanigans
- SDL backend for easier development/testing.
- Pull in smolinput and smolalsa to do input and sound too.

## Picking the mode on the DRM backend

The DRM backend scans out the connector's preferred mode, which on a big
monitor is more pixels than a slow machine can push. Ask for another one the
connector offers with

    SMOL2D_MODE=<w>x<h>[@<hz>]   e.g. 640x480; without a rate the highest wins

A 640x480 C8 frame is 300 KB against 2 MB at 1920x1080, and the monitor does
the scaling. No match keeps the preferred mode.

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

## Composing in software

A display with layers composes an ARGB layer over the one below it; one
without (a VNC server, a window) needs the pass done on the CPU.
`smol2d_px_over()`, `smol2d_px_fill_over()` and `smol2d_a8_over()` are that
pass: Porter and Duff's over, onto an opaque 0x00RRGGBB frame or onto
another layer. `make test` checks them.

## The VNC backend (libsmol2dvnc)

smol2d on a VNC socket, through smolrfb - the header-only RFB server
(`gitolite3@gitolite:smolrfb.git`), a submodule here as it is in fpgaslop:
`git submodule update --init smolrfb`. Every frame present() puts up goes to every viewer,
the rows that changed and no more; the drawing is the header's software
paths over plain memory, in any colourspace. The environment stands in for
a mode:

    SMOL2D_VNC=<port>          listen there (5900)
    SMOL2D_VNC_BIND=<addr>     on that address (127.0.0.1 by default)
    SMOL2D_VNC_SIZE=<w>x<h>    the first size (640x480)
    SMOL2D_VNC_NAME=<name>     the viewers' title

`smol2d_resize()` changes the size for every viewer that can follow
(DesktopSize) and says no while one that cannot is connected. Sound goes as
QEMU's audio extension, which gtk-vnc viewers play, through smolrfb_audio's
jitter buffer and resampler.

## Events, sound, size and the pointer

For a program that passes input on rather than playing with a few keys (an
emulator, a menu over one), every backend has:

    smol2d_getevent()     every key, as an X keysym and a Linux key code
                          (smol2d_keys.h fills in whichever the input lacks),
                          and the pointer: a place, or motion when grabbed
    smol2d_poll()         keep the display going and wait for input
    smol2d_resize()       ask for a display of another size
    smol2d_pointer()      grab the pointer for relative motion, hide the cursor
    smol2d_audio_*()      S16 stereo made on somebody else's clock

| Backend | Events           | Resize           | Pointer      | Sound                      |
| ------- | ---------------- | ---------------- | ------------ | -------------------------- |
| vnc     | keys, pointer    | yes              | grab, cursor | QEMU audio, clock-crossing |
| sdl     | keys, pointer    | yes (the window) | grab, cursor | SDL audio stream           |
| drm     | keys (smolinput) | no (the mode)    | no           | no (smolalsa later)        |
| nvda    | keys (smolinput) | no               | no           | no                         |

A program written against these runs on whichever backend it is linked
with: smol68k's machine views use the VNC one on the card host, and the very
same loop linked with the SDL one is a window on a desktop.

## The machine overlay (overlay/)

`smolov` frames an emulated or FPGA machine's picture for a person: a
border round it, a status bar under it (drive lamps with the track, power,
hard disk, frame rate, volume, a line saying what just happened) and a menu
over it on a hotkey (F12): back, pause where the machine can, reset (asks
first), insert and eject per drive through a file picker over the machine's
directories (games with several disks go in all at once), volume and mute,
the machine's own settings (scale, scanlines, joystick, mouse mode, ...),
the status bar, and a screenshot. The machine never sees the hotkey or
anything typed or clicked while the menu is up, and every key it was told
is down is let go of when the menu opens.

The bar and the menu are LVGL (v9.5, `/workspace/git/lvgl.git`), drawn as a
transparent ARGB8888 display of their own and composed over the picture
with `smol2d_px_over()` - the way lvshell's in-game overlay is drawn, on a
plane that happens to be a pass on the CPU. `smolov_show()` puts the
composed frame on a smol2d display and `smolov_event()` takes that
display's events, so the backend linked in decides where it appears - VNC
now, a window or a monitor later - and nothing above it changes.

A machine describes itself with `smolov_drive()`, `smolov_led()`,
`smolov_text()` and `smolov_setting()`, and is told what to do through
`struct smolov_ops` (key, pointer, reset, pause, insert, command, volume);
an action it has no callback for is left out of the menu. `smolov_ctl()`
takes the overlay's own control-file commands (`volume N`, `mute on|off`,
`menu on|off`, `bar on|off`, `pad N`, `shot [FILE]`, `dump FILE`,
`key KEYSYM...`, `click X Y`), and `smolov_audio()` applies the volume to
S16 stereo with a ramp.

    cd overlay && make LVGLDIR=/path/to/lvgl check

builds the library and `smolov_test`, which drives the menu the way a viewer
would over a test card, checks what the machine was and was not told, and
leaves a PNG of each step in `overlay/test-out/`. A host program includes
`overlay/smolov.mk` (see the top of it) for the objects and flags.
