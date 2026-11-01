# libsmol2dnvda

smol2d on an NVIDIA nv30/nv40 card, through
[smolnvda](../../smolnvda) — no mesa, no libdrm, no window system, and it
links static.

## What it is for

A program draws a small indexed frame and wants it on a whole screen. The DRM
backend does that on the CPU, expanding the palette while it scales. At
341x256 onto 1920x1080 that is two million pixels of work per frame, and on
the machines smol2d is aimed at the pixel traffic *is* the budget.

Here the CPU expands the palette into a staging buffer at the **game's** size,
and the card's SIFM engine — "scaled image from memory" — scales that to the
**screen's** size. 87 thousand pixels of CPU work instead of two million, and
the enlargement comes out bilinear filtered because the hardware filters for
free.

It is the 2D engine, not the 3D one. Stretching one image onto another through
the 3D pipeline would need a vertex program, a fragment program, a vertex
buffer, a texture unit and about twenty state atoms; SIFM is two objects and
fourteen method writes.

## What it buys

[automobiletheftgame68k](../../automobiletheftgame68k) drawing 341x256, on a
GeForce 6200 in a PowerMac G5, 30 seconds a run, same card and same mode for
both:

| mode | `libsmol2ddrm` (CPU) | `libsmol2dnvda` (card) | |
|---|---|---|---|
| 1024x768 | 731 frames, 24.4 fps | 1162 frames, 38.7 fps | 1.59x |
| 1920x1080 | 278 frames, 9.3 fps | 931 frames, 31.0 fps | **3.35x** |

The win grows with the screen, which is the design working rather than a
surprise: the CPU's share is fixed at the game's size, so everything the
display gets bigger by is the card's problem. At 1920x1080 that is the
difference between a game you cannot play and one you can.

## Scope

This implements the nine entry points a program that renders its own frames
needs:

    init  setsource  getbackbuffer  setpalette  tex_load
    present  getkey  getticks  close

The rest of smol2d's API is the drawing library — sprites, fills, pipelines,
render-to-texture — and a program using *that* wants `libsmol2ddrm`, which has
all of it in software and through libge. The unimplemented entry points return
`-ENOSYS` rather than being absent, so a link succeeds and the failure happens
at the call with a name attached.

C8 sessions only, and that is the point rather than a limitation: a true
colour program has no palette step to hand to anybody.

## Building

```sh
make SMOLNVDA=/path/to/smolnvda
```

Needs `smoldrm` and `smolinput` next door as usual, and smolnvda's headers.

## Environment

| | |
|---|---|
| `SMOL2D_DRM_CARD` | the card to use, overriding the search |
| `SMOL2D_DRM_MODE` | `WxH`, instead of the connector's preferred mode |
| `SMOL2D_KEYBOARD` | the input device, instead of the best one found |
| `SMOL2D_NVDA_CHECK` | verify every scanned-out pixel; see below |

### Which card

`SMOL2D_DRM_CARD`, then card1, card0, card2, card3 — the first one smolnvda
recognises, not merely the first that opens.

card1 before card0 deliberately. On the machine this was written for there are
two NVIDIA cards, the monitor is on the second, and the first has a DVI dummy
plug in it. **A dummy plug presents EDID**, so "the first card with a connected
output" picks the one nobody can see — which is what happened, and the game
looked like it was failing to display when it was displaying perfectly into a
plug. None of which is a substitute for naming the card when it matters.

## Is it actually right?

`SMOL2D_NVDA_CHECK=1` reads the scan-out buffer back after every frame and
compares each pixel against where it should have come from. It forces point
sampling while doing so, because bilinear has no exact expected answer, and
the reference mirrors the hardware's own arithmetic — `du/dx` is
`(sw << 20) / dw` and the source column is `(x * du) >> 20`, not the tidier
`x * sw / dw`, which rounds differently and would report mismatches that were
the test's fault.

It is slow by design and it is the only thing that distinguishes a working
blit from a plausible-looking one. A game that runs faster and shows
*something* proves the engine is fast, not that it is correct.

On a GeForce 6200 at 1024x768, running
[automobiletheftgame68k](../../automobiletheftgame68k):

```
smol2dnvda: PASS - 0 of 13369344 scanned-out pixels disagreed with the arithmetic
```
