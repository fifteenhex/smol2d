# libsmol2dnvda

smol2d on an NVIDIA nv30/nv40 card through smolnvda: no mesa, no libdrm,
statically linked.

The CPU expands the palette into a staging buffer at the program's size and
the card's 2D engine (SIFM, "scaled image from memory") scales it to the
screen, bilinear filtered.

C8 sessions only. Implemented: init, setsource, getbackbuffer, setpalette,
tex_load, tex_map and tex_touch (the backbuffer only), present, getticks,
getkey, waitkey, getevent (keys), poll, park and close. The drawing calls
(textures, fills, pipelines, masks) return `-ENOSYS`: a program that wants
them wants `libsmol2ddrm`.

## Building

    make -C libsmol2dnvda SMOLNVDA=/path/to/smolnvda

## Environment

`SMOL2D_DRM_CARD`, `SMOL2D_DRM_MODE`, `SMOL2D_KEYBOARD` and the
`SMOL2D_NVDA_*` debugging variables are in the top-level README.

Without `SMOL2D_DRM_CARD` the cards are tried in the order card1, card0,
card2, card3, taking the first that smolnvda recognises: a monitor on the
second card of two is the common case on a G5, and a dummy plug on the first
presents EDID like a monitor does.

`SMOL2D_NVDA_CHECK=1` compares every scanned-out pixel with the expected
scaling, point sampled, using the hardware's own arithmetic
(`du = (sw << 20) / dw`, source column `(x * du) >> 20`).

## Measured

A 341x256 game on a GeForce 6200 in a PowerMac G5, 30 s per run, same card and
mode for both backends:

| mode      | `libsmol2ddrm` (CPU) | `libsmol2dnvda` (card) | speedup |
| --------- | -------------------- | ---------------------- | ------- |
| 1024x768  | 731 frames, 24.4 fps | 1162 frames, 38.7 fps  | 1.59x   |
| 1920x1080 | 278 frames, 9.3 fps  | 931 frames, 31.0 fps   | 3.35x   |

`SMOL2D_NVDA_CHECK` at 1024x768: 0 of 13369344 scanned-out pixels wrong.
