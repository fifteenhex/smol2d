# smol2d design

The API is in `include/smol2d.h`; this is why it is shaped the way it is, and
what is not done.

## Goals

- Old 2D hardware's primitives as the model: fills, blits with a colour key, a
  mask, a flip and a raster op.
- A frame is data, not calls: a list of ops that a backend validates once and
  runs many times, so it can be handed to a blitter, a 2D engine or generated
  code later without the API changing.
- No colourspace conversion in the drawing. The program picks a colourspace
  and everything it hands over is already in it. The one conversion is at
  scan-out (C8 through the palette onto a 16 or 32 bit buffer, a turn for an
  upside down panel), once a frame.

Not goals: scaling or alpha blending in the ops (blits carry alpha across, they
do not blend), a scene graph, threads.

## The model

| thing    | what it is                                                                       |
| -------- | -------------------------------------------------------------------------------- |
| context  | the backend, the display and the backbuffer                                      |
| texture  | pixels in the context's colourspace; the backbuffer is one                       |
| mask     | 1bpp, in destination coordinates: where a bit is 0 the destination is left alone |
| op       | one drawing operation, plain data, with its own destination                      |
| pipeline | a list of ops, validated once and run every frame                                |

A frame: write the dynamic fields, run the pipeline, present.

## Pipelines

`smol2d_pipeline_create()` copies the ops into memory the backend owns; the
caller's array can be freed afterwards. `smol2d_pipeline_params()` returns the
backend's copy of an op, and the program writes the dynamic fields of that
copy between runs.

Every field is one of two kinds:

| op   | structural           | dynamic      |
| ---- | -------------------- | ------------ |
| all  | type, dst, mask, rop | -            |
| FILL | -                    | rect, colour |
| BLIT | src, from, flip      | x, y         |

Structural fields are read at create time: changing one means a new pipeline.
Dynamic fields are read on every run. This is what lets a backend check
formats, pick a routine per op and build descriptors once, and reload only the
numbers that move.

Ops run in list order. Clipping (`smol2d_setclip()`) and the mask for
`smol2d_tex_clear()` (`smol2d_setmask()`) are backend state, not ops.

## Damage

The DRM backend keeps, per scan-out buffer, the rectangles changed since that
buffer was last written: the union of the ops' destination rectangles, merged
when the list fills. `present()` copies only those, and passes the same list
to the kernel as `DIRTYFB`. An op through a mask reports its whole rectangle.

## Not done

- More ops: `SPRITES` (a batch of blits from an array the pipeline owns),
  `TILES` (a tilemap through a tileset, with scroll and wrap), `SCROLL`
  (overlap-safe move within a texture), `LINE`, `CLIP` and `PALETTE` (at a
  scanline) as ops.
- `smol2d_run()`, a one-shot compile, run and discard.
- Capabilities (what a backend accelerates), `flush()` and asynchronous runs.
- Indexed colourspaces narrower than 8 bits, with palette banks; a 1bpp
  colourspace for 1bpp panels; planar formats.

Open questions: where a C4 palette bank comes from (op or tilemap entry);
whether `SPRITES` keeps array order; integer scaling as an op flag.
