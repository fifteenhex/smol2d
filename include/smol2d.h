/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef __SMOL2D_H
#define __SMOL2D_H

#ifndef NOLIBC
#include <stdint.h>
#include <string.h>
#endif

struct smol2d_tex {
	unsigned int w, h;
};

struct smol2d_rect {
	int x, y;
	unsigned int w, h;
};

/* from picks a frame out of a sheet; a zero sized one is the whole texture */
struct smol2d_sprite {
	struct smol2d_tex *tex;
	struct smol2d_rect from;
	int x, y;
	unsigned int flip;
};

struct smol2d_colour_chunky {
	uint8_t r, g, b;
};

struct smol2d_colour_indexed {
	uint8_t index;
};

/*
 * transparency is 255 - alpha, so that a colour that does not set it is
 * opaque. Only colourspaces with alpha keep it. smol2d_colour_argb() makes
 * one from an alpha.
 */
struct smol2d_colour {
	union {
		struct smol2d_colour_chunky chunky;
		struct smol2d_colour_indexed indexed;
	};
	uint8_t transparency;
};

#define SMOL2D_TRANSPARENT	255

/* Nothing at all, for clearing an overlay to */
#define SMOL2D_COLOUR_NONE	{ .transparency = SMOL2D_TRANSPARENT }

static inline struct smol2d_colour smol2d_colour_argb(uint8_t a, uint8_t r,
						      uint8_t g, uint8_t b)
{
	struct smol2d_colour colour = {
		.chunky = { .r = r, .g = g, .b = b },
		.transparency = (uint8_t)(255 - a),
	};

	return colour;
}

struct smol2d_palette {
	struct smol2d_colour_chunky colours[256];
};

struct smol2d_mask {
	unsigned int w, h;
	unsigned int stride;
	uint8_t *bits;
};

struct smol2d_drawlist {
	struct smol2d_sprite **sprites;
	unsigned int nsprites;
};

/* How a source pixel is combined with the one already there */
enum smol2d_rop {
	SMOL2D_ROP_COPY,
	SMOL2D_ROP_AND,
	SMOL2D_ROP_OR,
	SMOL2D_ROP_XOR,
};

#define SMOL2D_FLIP_X	(1u << 0)
#define SMOL2D_FLIP_Y	(1u << 1)

/*
 * What a pixel is. A session uses one throughout: the backbuffer, every
 * texture, the pixels given to smol2d_tex_load() and the key given to
 * smol2d_tex_setkey().
 *
 * Alpha is carried, never blended: a blit copies the source's alpha into the
 * destination. It is for a display that composes this layer over others.
 */
enum smol2d_colourspace {
	/* 8bit indexed colour, one byte a pixel */
	SMOL2D_CS_C8,
	/* 16bpp, a native endian uint16_t of 5:6:5 red high */
	SMOL2D_CS_RGB565,
	/* 32bpp, a native endian uint32_t of 0xAARRGGBB */
	SMOL2D_CS_ARGB8888,
	/* 16bpp, a native endian uint16_t of 0xARGB, four bits each */
	SMOL2D_CS_ARGB4444,
	/* 16bpp, a native endian uint16_t of alpha in bit 15 then 5:5:5 */
	SMOL2D_CS_ARGB1555,
	/*
	 * C8, never scanned out as C8: expanded through the palette on the way
	 * to a 16 or 32 bit buffer, so a palette change redraws the screen.
	 */
	SMOL2D_CS_C8_EMULATED,
	/*
	 * C8 that the host at the other end of the display expands: the buffer
	 * holds the changed rectangle as indices behind a header and the
	 * palette (SMOL2D_C8P_MAGIC). On a mode of 640x400 or more the
	 * backbuffer is half the mode each way and the host doubles it. Only
	 * for a host that understands it (smol68kctl's virtio-gpu).
	 */
	SMOL2D_CS_C8_PACKED,
};

/*
 * The packed frame, at the start of the dumb buffer. Fields are big-endian
 * whatever the guest is:
 *
 *   0  'S' 'C' '8' 'P'
 *   4  u16 x, u16 y        where the rectangle goes, in backbuffer pixels
 *   8  u16 w, u16 h
 *  12  u8 scale            backbuffer pixel to screen pixels, each way
 *  13  u8 0, u16 0
 *  16  palette, 256 x r g b
 * 784  w * h indices, row after row with no padding
 */
#define SMOL2D_C8P_MAGIC	"SC8P"
#define SMOL2D_C8P_HDR		16
#define SMOL2D_C8P_PAYLOAD	(SMOL2D_C8P_HDR + 256 * 3)

/* Whether a session is indexed colour, however it reaches the screen */
static inline int smol2d_cs_indexed(enum smol2d_colourspace cs)
{
	return cs == SMOL2D_CS_C8 || cs == SMOL2D_CS_C8_EMULATED ||
	       cs == SMOL2D_CS_C8_PACKED;
}


static inline unsigned int smol2d_cs_bpp(enum smol2d_colourspace cs)
{
	switch (cs) {
	case SMOL2D_CS_C8:
	case SMOL2D_CS_C8_EMULATED:
	case SMOL2D_CS_C8_PACKED:
		return 1;
	case SMOL2D_CS_RGB565:
	case SMOL2D_CS_ARGB4444:
	case SMOL2D_CS_ARGB1555:
		return 2;
	case SMOL2D_CS_ARGB8888:
		return 4;
	}

	return 0;
}

/* Whether a pixel of the colourspace has alpha in it */
static inline int smol2d_cs_hasalpha(enum smol2d_colourspace cs)
{
	return cs == SMOL2D_CS_ARGB8888 || cs == SMOL2D_CS_ARGB4444 ||
	       cs == SMOL2D_CS_ARGB1555;
}

/*
 * Bring up the backend. 0 on success. On DRM, SMOL2D_SURFACE_FD(S) and
 * SMOL2D_SURFACE in the environment make this smol2d_init_surfaces() on the
 * buffers they name (see README.md).
 */
int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs);

/*
 * A buffer another process scans out: a dma-buf fd, which stays the caller's,
 * its size, stride in bytes, and DRM fourcc (0 for the colourspace's own).
 */
struct smol2d_surface {
	int fd;
	unsigned int width, height;
	unsigned int stride;
	uint32_t fourcc;
};

/*
 * Draw into up to four buffers another process scans out, rather than owning
 * the display: no DRM master, no modeset. present() writes the frame into the
 * next buffer. With more than one, the owner is told which is finished over
 * smolbus (SMOL2D_SURFACE_SHOW and _PANEL); without smolbus only the first is
 * used and frames tear. DRM backend only.
 */
int smol2d_init_surfaces(void **backend_cntx, enum smol2d_colourspace cs,
			 const struct smol2d_surface *surfaces,
			 unsigned int nsurfaces);

static inline int smol2d_init_surface(void **backend_cntx,
				      enum smol2d_colourspace cs, int dmabuf_fd,
				      unsigned int width, unsigned int height,
				      unsigned int stride)
{
	struct smol2d_surface surface = {
		.fd = dmabuf_fd,
		.width = width,
		.height = height,
		.stride = stride,
	};

	return smol2d_init_surfaces(backend_cntx, cs, &surface, 1);
}

/* The palette, for an indexed session; a true colour one ignores it */
int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette);

/*
 * The rectangle and the mask smol2d_tex_clear() is limited to; NULL for none.
 * Pipeline ops carry their own mask and are clipped to their destination.
 */
int smol2d_setclip(void *backend_cntx, const struct smol2d_rect *clip);
int smol2d_setmask(void *backend_cntx, const struct smol2d_mask *mask);

/*
 * A 1bpp mask, all zero: bit 7 of bits[0] is (0, 0), rows are stride bytes.
 * Where a bit is 0 a masked op leaves the destination alone.
 */
int smol2d_mask_create(void *backend_cntx, struct smol2d_mask **mask,
		       unsigned int width, unsigned int height);
void smol2d_mask_destroy(void *backend_cntx, struct smol2d_mask *mask);

/* The texture the frame is drawn into */
struct smol2d_tex *smol2d_getbackbuffer(void *backend_cntx);

/*
 * A backbuffer of w x h, no bigger than the display, which present() stretches
 * to fill it. 0 if done, and the backbuffer is w x h from then on; non-zero if
 * not, and nothing has changed. The display's own size goes back to unscaled.
 */
int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h);

/* A texture of width x height, contents undefined until loaded or cleared */
int smol2d_tex_create(void *backend_cntx,
		      struct smol2d_tex **tex,
		      unsigned int width, unsigned int height);

void smol2d_tex_destroy(void *backend_cntx, struct smol2d_tex *tex);

/*
 * Fill a texture from memory: w * h pixels in the session's colourspace, rows
 * packed with nothing between them.
 */
int smol2d_tex_load(void *backend_cntx, struct smol2d_tex *tex, const uint8_t *pixels);

/*
 * A texture's pixels, for drawing into directly: *stride bytes a row, at the
 * same address for the texture's life. Say what changed with
 * smol2d_tex_touch(); on the backbuffer, that is what the next present()
 * sends to the screen.
 */
uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride);
int smol2d_tex_touch(void *backend_cntx, struct smol2d_tex *tex,
		     const struct smol2d_rect *rect);

/* Fill a texture with a colour, within the clip and mask if set */
int smol2d_tex_clear(void *backend_cntx, struct smol2d_tex *tex, const struct smol2d_colour *colour);

/*
 * The pixel value a blit from this texture skips, or -1 for none: a raw pixel
 * in the session's colourspace, compared exactly. It must fit a non-negative
 * int, so an ARGB8888 key has alpha below 0x80. Without a key, transparent
 * pixels are copied like any other.
 */
int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key);

/* Blit every sprite in the list onto tex, in order, clipped to it */
int smol2d_tex_renderto(void *backend_cntx, struct smol2d_tex *tex, struct smol2d_drawlist *drawlist);

/*
 * Turn the frame by 0 or 180 degrees on the way to the screen, for a panel
 * fitted upside down. SMOL2D_ROTATE sets it from the environment. A window
 * (sdl) accepts 180 and does nothing; vnc and nvda refuse it.
 */
int smol2d_setrotation(void *backend_cntx, unsigned int degrees);

/* Put the backbuffer on the screen, paced by smol2d_setframerate() */
int smol2d_present(void *backend_cntx);

/*
 * Present into the first buffer of a handed-over ring and leave the panel
 * there, before handing the screen to a program that only knows that buffer.
 * A no-op otherwise.
 */
int smol2d_park(void *backend_cntx);

/*
 * Drawing as data. smol2d_pipeline_create() copies the ops; between runs only
 * the fields marked dynamic may change, written through the pointer
 * smol2d_pipeline_params() returns. See docs/design.md.
 */
enum smol2d_optype {
	SMOL2D_OP_FILL,
	SMOL2D_OP_BLIT,
};

struct smol2d_op {
	enum smol2d_optype type;		/* structural */
	struct smol2d_tex *dst;			/* structural */
	const struct smol2d_mask *mask;		/* structural, none if null */
	enum smol2d_rop rop;			/* structural */

	union {
		struct {
			struct smol2d_rect rect;	/* dynamic */
			struct smol2d_colour colour;	/* dynamic */
		} fill;

		struct {
			struct smol2d_tex *src;		/* structural */
			struct smol2d_rect from;	/* structural */
			unsigned int flip;		/* structural */
			int x, y;			/* dynamic */
		} blit;
	};
};

struct smol2d_pipeline;

int smol2d_pipeline_create(void *backend_cntx, const struct smol2d_op *ops,
			   unsigned int nops, struct smol2d_pipeline **pipeline);
struct smol2d_op *smol2d_pipeline_params(struct smol2d_pipeline *pipeline, unsigned int op);
int smol2d_pipeline_run(void *backend_cntx, struct smol2d_pipeline *pipeline);
void smol2d_pipeline_destroy(void *backend_cntx, struct smol2d_pipeline *pipeline);

/* Milliseconds since init */
uint64_t smol2d_getticks(void *backend_cntx);

/* present() returns no more than fps times a second; 0 for no limit */
int smol2d_setframerate(void *backend_cntx, unsigned int fps);

/* The keys smol2d_getkey() names; smol2d_code_key() maps a Linux code */
enum smol2d_key {
	SMOL2D_KEY_OTHER = 0,
	SMOL2D_KEY_SPACE,
	SMOL2D_KEY_UP,
	SMOL2D_KEY_DOWN,
	SMOL2D_KEY_LEFT,
	SMOL2D_KEY_RIGHT,
	SMOL2D_KEY_ENTER,
	SMOL2D_KEY_ESC,
	SMOL2D_KEY_CTRL,
	SMOL2D_KEY_SHIFT,
	SMOL2D_KEY_ALT,
	SMOL2D_KEY_TAB,
	SMOL2D_KEY_Y,
	SMOL2D_KEY_N,
	SMOL2D_KEY_0,
	SMOL2D_KEY_1,
	SMOL2D_KEY_2,
	SMOL2D_KEY_3,
	SMOL2D_KEY_4,
	SMOL2D_KEY_5,
	SMOL2D_KEY_6,
	SMOL2D_KEY_7,
	SMOL2D_KEY_8,
	SMOL2D_KEY_9,
	SMOL2D_KEY_COMMA,
	SMOL2D_KEY_PERIOD,
	SMOL2D_KEY_MINUS,
	SMOL2D_KEY_EQUALS,
};

/*
 * The next key pressed or released: 1 if there was one, 0 if not. Keys
 * without a name come back as SMOL2D_KEY_OTHER.
 */
int smol2d_getkey(void *backend_cntx, enum smol2d_key *key, int *down);

/*
 * Wait up to timeout milliseconds for a key: 1 if one is waiting, 0 if not.
 * 0 does not wait.
 */
int smol2d_waitkey(void *backend_cntx, unsigned int timeout);

/*
 * Every key, as an X keysym and a Linux key code (each filled in from the
 * other where smol2d_keys.h can), and the pointer. Events and
 * smol2d_getkey() share one queue: use one or the other.
 */
enum smol2d_evtype {
	SMOL2D_EV_NONE,
	SMOL2D_EV_KEY,
	SMOL2D_EV_POINTER,
	/* the display is going (its window was closed) */
	SMOL2D_EV_QUIT,
};

/* buttons, as RFB numbers them */
#define SMOL2D_BUTTON_LEFT	(1u << 0)
#define SMOL2D_BUTTON_MIDDLE	(1u << 1)
#define SMOL2D_BUTTON_RIGHT	(1u << 2)
#define SMOL2D_BUTTON_WHEELUP	(1u << 3)
#define SMOL2D_BUTTON_WHEELDOWN	(1u << 4)

struct smol2d_event {
	enum smol2d_evtype type;
	/* KEY */
	uint32_t keysym;	/* X11 keysym, 0 if the backend cannot say */
	uint16_t code;		/* Linux KEY_*, 0 if the backend cannot say */
	int down;
	/*
	 * POINTER: where it is in backbuffer pixels, or with relative set how
	 * far it moved - a viewer or window that has grabbed the pointer for a
	 * game (smol2d_pointer()) sends motion, not places.
	 */
	int x, y;
	int relative;
	unsigned int buttons;
	/* which of several people at one display it came from (VNC viewers) */
	int seat;
};

/* The next event: 1 if there was one, 0 if not */
int smol2d_getevent(void *backend_cntx, struct smol2d_event *event);

/*
 * Keep the display going and wait up to timeout_ms for input: a backend with
 * work of its own between frames (viewers connecting, sound to send) does it
 * here. 1 if there is an event waiting, 0 if not, negative if the display has
 * gone.
 */
int smol2d_poll(void *backend_cntx, unsigned int timeout_ms);

/*
 * Ask for a display of w x h. 0 if it followed - the backbuffer is that size
 * from now on, and textures made before are kept - and -1 if it cannot (a
 * fixed mode, a viewer that cannot follow), when nothing has changed.
 */
int smol2d_resize(void *backend_cntx, unsigned int w, unsigned int h);

/*
 * How the pointer is wanted: relative (motion, for a game that steers with
 * the mouse; the display grabs it if it can) or absolute, and whether the
 * display's own cursor is drawn (hidden when the program draws its own).
 * 0 if the backend did it, -1 if it has no such thing.
 */
int smol2d_pointer(void *backend_cntx, int relative, int hide_cursor);

/*
 * Sound, where the display has a way to it: interleaved stereo S16 made at
 * `rate` frames a second on somebody else's clock (an emulated machine's),
 * played on ours. A backend that has to cross clocks does it (the VNC one
 * with smolrfb_audio's jitter buffer and resampler). open() is -1 where
 * there is no sound; gap() says what comes next does not follow on; stats()
 * says how much is waiting.
 */
int smol2d_audio_open(void *backend_cntx, double rate);
int smol2d_audio_write(void *backend_cntx, const int16_t *lr, size_t frames);
void smol2d_audio_gap(void *backend_cntx);
int smol2d_audio_stats(void *backend_cntx, double *fill_ms);

/* Put the display back and free everything */
void smol2d_close(void *backend_cntx);

/* Helpers */

/*
 * Filling and copying runs of bytes. nolibc's memset and memcpy go a byte at
 * a time, which on a 68040 is most of a frame, so under nolibc these go a
 * 32 bit word at a time once aligned. With a libc they are memset and memcpy.
 */
static inline void smol2d_c8_set(uint8_t *at, uint8_t value, unsigned int n)
{
#ifdef NOLIBC
	uint32_t wide = value;

	wide |= wide << 8;
	wide |= wide << 16;

	while (n && ((uintptr_t)at & 3)) {
		*at++ = value;
		n--;
	}

	while (n >= 16) {
		((uint32_t *)at)[0] = wide;
		((uint32_t *)at)[1] = wide;
		((uint32_t *)at)[2] = wide;
		((uint32_t *)at)[3] = wide;
		at += 16;
		n -= 16;
	}

	while (n >= 4) {
		*(uint32_t *)at = wide;
		at += 4;
		n -= 4;
	}

	while (n--)
		*at++ = value;
#else
	memset(at, value, n);
#endif
}

static inline void smol2d_c8_copyrun(uint8_t *to, const uint8_t *from, unsigned int n)
{
#ifdef NOLIBC
	/* words only when both ends can be aligned together */
	if (((uintptr_t)to ^ (uintptr_t)from) & 3) {
		while (n--)
			*to++ = *from++;

		return;
	}

	while (n && ((uintptr_t)to & 3)) {
		*to++ = *from++;
		n--;
	}

	while (n >= 16) {
		((uint32_t *)to)[0] = ((const uint32_t *)from)[0];
		((uint32_t *)to)[1] = ((const uint32_t *)from)[1];
		((uint32_t *)to)[2] = ((const uint32_t *)from)[2];
		((uint32_t *)to)[3] = ((const uint32_t *)from)[3];
		to += 16;
		from += 16;
		n -= 16;
	}

	while (n >= 4) {
		*(uint32_t *)to = *(const uint32_t *)from;
		to += 4;
		from += 4;
		n -= 4;
	}

	while (n--)
		*to++ = *from++;
#else
	memcpy(to, from, n);
#endif
}

/* A pixel of any depth is passed around as a uint32_t; see the px helpers */
static inline uint32_t smol2d_px_combine(uint32_t was, uint32_t with,
					 enum smol2d_rop rop)
{
	switch (rop) {
	case SMOL2D_ROP_AND:
		return was & with;
	case SMOL2D_ROP_OR:
		return was | with;
	case SMOL2D_ROP_XOR:
		return was ^ with;
	case SMOL2D_ROP_COPY:
	default:
		return with;
	}
}

static inline int smol2d_mask_bit(const struct smol2d_mask *mask,
				  unsigned int x, unsigned int y)
{
	if (x >= mask->w || y >= mask->h)
		return 0;

	return mask->bits[(size_t)y * mask->stride + x / 8] & (0x80u >> (x % 8));
}

/*
 * The general blit: a rectangle of a source onto a destination, with an
 * optional colour key, mask (in destination coordinates), flip and raster op.
 * Clipping is counted in source columns and rows, because a flipped sprite
 * clipped at one edge loses the far end of its image.
 */
static inline void smol2d_c8_blit_masked(uint8_t *dst, unsigned int dstw, unsigned int dsth,
					 unsigned int dststride,
					 const uint8_t *src, unsigned int srcstride,
					 unsigned int sx, unsigned int sy,
					 unsigned int sw, unsigned int sh,
					 int x, int y, int key, unsigned int flip,
					 enum smol2d_rop rop, const struct smol2d_mask *mask)
{
	unsigned int skipx = 0, skipy = 0, w = sw, h = sh, row, col;

	if (!sw || !sh)
		return;

	if (x < 0) {
		if ((unsigned int)-x >= w)
			return;
		skipx = (unsigned int)-x;
		w -= skipx;
		x = 0;
	}

	if (y < 0) {
		if ((unsigned int)-y >= h)
			return;
		skipy = (unsigned int)-y;
		h -= skipy;
		y = 0;
	}

	if ((unsigned int)x >= dstw || (unsigned int)y >= dsth)
		return;

	if (w > dstw - (unsigned int)x)
		w = dstw - (unsigned int)x;
	if (h > dsth - (unsigned int)y)
		h = dsth - (unsigned int)y;

	for (row = 0; row < h; row++) {
		unsigned int dy = (unsigned int)y + row;
		unsigned int srow = skipy + row;
		const uint8_t *from;
		uint8_t *to = dst + (size_t)dy * dststride + (unsigned int)x;

		if (flip & SMOL2D_FLIP_Y)
			srow = sh - 1 - srow;

		from = src + (size_t)(sy + srow) * srcstride + sx;

		/* The common case, a plain copy, is a row at a time */
		if (key < 0 && !mask && !(flip & SMOL2D_FLIP_X) &&
		    rop == SMOL2D_ROP_COPY) {
			memcpy(to, from + skipx, w);
			continue;
		}

		for (col = 0; col < w; col++) {
			unsigned int scol = skipx + col;
			uint8_t pixel;

			if (flip & SMOL2D_FLIP_X)
				scol = sw - 1 - scol;

			pixel = from[scol];

			if (key >= 0 && pixel == (uint8_t)key)
				continue;

			if (mask && !smol2d_mask_bit(mask, (unsigned int)x + col, dy))
				continue;

			to[col] = (uint8_t)smol2d_px_combine(to[col], pixel, rop);
		}
	}
}

/* Whole texture, no mask, no flip: a copy a row at a time */
static inline void smol2d_c8_blit(uint8_t *dst, unsigned int dstw, unsigned int dsth,
				  const uint8_t *src, unsigned int srcw, unsigned int srch,
				  unsigned int x, unsigned int y, int key)
{
	unsigned int w, h, row, col;

	if (x >= dstw || y >= dsth)
		return;

	w = srcw < dstw - x ? srcw : dstw - x;
	h = srch < dsth - y ? srch : dsth - y;

	for (row = 0; row < h; row++) {
		const uint8_t *from = src + (size_t)row * srcw;
		uint8_t *to = dst + (size_t)(y + row) * dstw + x;

		if (key < 0) {
			smol2d_c8_copyrun(to, from, w);
			continue;
		}

		for (col = 0; col < w; col++) {
			if (from[col] != (uint8_t)key)
				to[col] = from[col];
		}
	}
}

static inline void smol2d_c8_fill_masked(uint8_t *dst, unsigned int dstw, unsigned int dsth,
					 unsigned int dststride,
					 int x, int y, unsigned int w, unsigned int h,
					 uint8_t index, const struct smol2d_mask *mask)
{
	unsigned int row, col;

	if (x < 0) {
		if ((unsigned int)-x >= w)
			return;
		w -= (unsigned int)-x;
		x = 0;
	}

	if (y < 0) {
		if ((unsigned int)-y >= h)
			return;
		h -= (unsigned int)-y;
		y = 0;
	}

	if ((unsigned int)x >= dstw || (unsigned int)y >= dsth)
		return;

	if (w > dstw - (unsigned int)x)
		w = dstw - (unsigned int)x;
	if (h > dsth - (unsigned int)y)
		h = dsth - (unsigned int)y;

	if (!mask && w == 1) {
		uint8_t *to = dst + (size_t)((unsigned int)y) * dststride + (unsigned int)x;

		for (row = 0; row < h; row++, to += dststride)
			*to = index;

		return;
	}

	for (row = 0; row < h; row++) {
		unsigned int dy = (unsigned int)y + row;
		uint8_t *to = dst + (size_t)dy * dststride + (unsigned int)x;

		if (!mask) {
			smol2d_c8_set(to, index, w);
			continue;
		}

		for (col = 0; col < w; col++) {
			if (smol2d_mask_bit(mask, (unsigned int)x + col, dy))
				to[col] = index;
		}
	}
}

static inline void smol2d_c8_fill(uint8_t *dst, unsigned int dstw, unsigned int dsth,
				  int x, int y, unsigned int w, unsigned int h,
				  uint8_t index)
{
	smol2d_c8_fill_masked(dst, dstw, dsth, dstw, x, y, w, h, index, NULL);
}

/*
 * C8 to 32bpp through clut, 256 pixels in whatever format the destination
 * wants. dstpitch in bytes, srcstride in pixels.
 */
static inline void smol2d_c8_expand(void *dst, unsigned int dstpitch,
				    const uint8_t *src, unsigned int srcstride,
				    unsigned int w, unsigned int h,
				    const uint32_t *clut)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint32_t *to = (uint32_t *)((uint8_t *)dst + (size_t)row * dstpitch);
		const uint8_t *from = src + (size_t)row * srcstride;

		for (col = 0; col < w; col++)
			to[col] = clut[from[col]];
	}
}

/* The palette in the form smol2d_c8_expand() wants, for an XRGB8888 target */
static inline void smol2d_c8_clut(uint32_t *clut, const struct smol2d_palette *palette)
{
	unsigned int i;

	for (i = 0; i < 256; i++) {
		const struct smol2d_colour_chunky *c = &palette->colours[i];

		clut[i] = ((uint32_t)c->r << 16) | ((uint32_t)c->g << 8) | c->b;
	}
}

static inline void smol2d_c8_copy(void *dst, unsigned int dstpitch,
				  const uint8_t *src, unsigned int w, unsigned int h)
{
	unsigned int row;

	for (row = 0; row < h; row++)
		smol2d_c8_copyrun((uint8_t *)dst + (size_t)row * dstpitch,
				  src + (size_t)row * w, w);
}

/* The same copy turned by 180 degrees */
static inline void smol2d_c8_copy_rot180(void *dst, unsigned int dstpitch,
					 const uint8_t *src, unsigned int w,
					 unsigned int h)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint8_t *d = (uint8_t *)dst + (size_t)row * dstpitch;
		const uint8_t *s = src + (size_t)(h - 1 - row) * w + w;

		for (col = 0; col < w; col++)
			*d++ = *--s;
	}
}

/* C8 to 16bpp through a lookup table, optionally turned by 180 degrees */
static inline void smol2d_c8_copy_lut16(void *dst, unsigned int dstpitch,
					const uint8_t *src, unsigned int w,
					unsigned int h, const uint16_t *lut,
					int rot180)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint16_t *d = (uint16_t *)((uint8_t *)dst + (size_t)row * dstpitch);

		if (rot180) {
			const uint8_t *s = src + (size_t)(h - 1 - row) * w + w;

			for (col = 0; col < w; col++)
				*d++ = lut[*--s];
		} else {
			const uint8_t *s = src + (size_t)row * w;

			for (col = 0; col < w; col++)
				*d++ = lut[*s++];
		}
	}
}

/* The same, stretched to dw x dh, nearest neighbour */
static inline void smol2d_c8_scale_lut16(void *dst, unsigned int dstpitch,
					 unsigned int dw, unsigned int dh,
					 const uint8_t *src, unsigned int sw,
					 unsigned int sh, const uint16_t *lut)
{
	unsigned int row, col;

	for (row = 0; row < dh; row++) {
		uint16_t *d = (uint16_t *)((uint8_t *)dst + (size_t)row * dstpitch);
		const uint8_t *s = src + (size_t)(row * sh / dh) * sw;

		if (dw == sw * 2) {
			/* the common one: every pixel twice, written as pairs */
			uint32_t *d32 = (uint32_t *)d;

			for (col = 0; col < sw; col++) {
				uint32_t v = lut[s[col]];

				d32[col] = v | (v << 16);
			}
		} else {
			for (col = 0; col < dw; col++)
				*d++ = lut[s[col * sw / dw]];
		}
	}
}

/* A 16bpp frame stretched to dw x dh, nearest neighbour */
static inline void smol2d_px_scale16(void *dst, unsigned int dstpitch,
				     unsigned int dw, unsigned int dh,
				     const void *src, unsigned int srcpitch,
				     unsigned int sw, unsigned int sh)
{
	unsigned int row, col;

	for (row = 0; row < dh; row++) {
		uint16_t *d = (uint16_t *)((uint8_t *)dst + (size_t)row * dstpitch);
		const uint16_t *s = (const uint16_t *)((const uint8_t *)src +
				    (size_t)(row * sh / dh) * srcpitch);

		if (dw == sw * 2) {
			/* the common one: every pixel twice, written as pairs */
			uint32_t *d32 = (uint32_t *)d;

			for (col = 0; col < sw; col++) {
				uint32_t v = s[col];

				d32[col] = v | (v << 16);
			}
		} else if (dw == sw) {
			memcpy(d, s, (size_t)dw * 2);
		} else {
			/*
			 * Step a 16.16 accumulator rather than working out
			 * col * sw / dw each time.  A divide per pixel is
			 * two million divides a frame at 1080p, which costs
			 * more than the stretch saves and makes the whole
			 * exercise pointless.
			 */
			uint32_t step = ((uint32_t)sw << 16) / dw;
			uint32_t acc = 0;

			for (col = 0; col < dw; col++) {
				*d++ = s[acc >> 16];
				acc += step;
			}
		}
	}
}

/* C8 to 32bpp through a lookup table, optionally turned by 180 degrees */
static inline void smol2d_c8_copy_lut32(void *dst, unsigned int dstpitch,
					const uint8_t *src, unsigned int w,
					unsigned int h, const uint32_t *lut,
					int rot180)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint32_t *d = (uint32_t *)((uint8_t *)dst + (size_t)row * dstpitch);

		if (rot180) {
			const uint8_t *s = src + (size_t)(h - 1 - row) * w + w;

			for (col = 0; col < w; col++)
				*d++ = lut[*--s];
		} else {
			const uint8_t *s = src + (size_t)row * w;

			for (col = 0; col < w; col++)
				*d++ = lut[*s++];
		}
	}
}

/* A rectangle of the frame through the lookup tables; the source has a stride */
static inline void smol2d_c8_expand16(void *dst, unsigned int dstpitch,
				      const uint8_t *src, unsigned int srcstride,
				      unsigned int w, unsigned int h,
				      const uint16_t *lut)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint16_t *to = (uint16_t *)((uint8_t *)dst + (size_t)row * dstpitch);
		const uint8_t *from = src + (size_t)row * srcstride;

		for (col = 0; col < w; col++)
			to[col] = lut[from[col]];
	}
}

static inline void smol2d_c8_expand32(void *dst, unsigned int dstpitch,
				      const uint8_t *src, unsigned int srcstride,
				      unsigned int w, unsigned int h,
				      const uint32_t *lut)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint32_t *to = (uint32_t *)((uint8_t *)dst + (size_t)row * dstpitch);
		const uint8_t *from = src + (size_t)row * srcstride;

		for (col = 0; col < w; col++)
			to[col] = lut[from[col]];
	}
}

/*
 * RGB565 to opaque ARGB8888. The top bits are replicated into the bottom ones,
 * so 0x1f becomes 0xff. Each row is read into a buffer first with memcpy: the
 * source may be uncached, where reading it a pixel at a time is far slower.
 */
#ifndef SMOL2D_ROW_MAX
#define SMOL2D_ROW_MAX	2048
#endif
static inline void smol2d_rgb565_copy_argb32(void *dst, unsigned int dstpitch,
					     const uint16_t *src,
					     unsigned int srcpitch,
					     unsigned int w, unsigned int h,
					     int rot180)
{
	uint16_t line[SMOL2D_ROW_MAX];
	unsigned int row, col, x0, n;

	for (row = 0; row < h; row++) {
		const uint8_t *from = (const uint8_t *)src +
			(size_t)(rot180 ? h - 1 - row : row) * srcpitch;
		uint32_t *d = (uint32_t *)((uint8_t *)dst + (size_t)row * dstpitch);

		/* a row longer than the buffer goes a buffer-full at a time */
		for (x0 = 0; x0 < w; x0 += n) {
			const uint16_t *s = line;
			int step = 1;

			n = w - x0 < SMOL2D_ROW_MAX ? w - x0 : SMOL2D_ROW_MAX;

			if (rot180) {
				memcpy(line, from + (size_t)(w - x0 - n) * sizeof(line[0]),
				       (size_t)n * sizeof(line[0]));
				s += n - 1;
				step = -1;
			} else {
				memcpy(line, from + (size_t)x0 * sizeof(line[0]),
				       (size_t)n * sizeof(line[0]));
			}

			for (col = 0; col < n; col++, s += step) {
				uint32_t p = *s;
				uint32_t r = (p >> 11) & 0x1f;
				uint32_t g = (p >> 5) & 0x3f;
				uint32_t b = p & 0x1f;

				r = (r << 3) | (r >> 2);
				g = (g << 2) | (g >> 4);
				b = (b << 3) | (b >> 2);

				*d++ = 0xff000000u | (r << 16) | (g << 8) | b;
			}
		}
	}
}

/* 8 bits a channel down to RGB565, which is what the lookup table holds */
static inline uint16_t smol2d_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((r & 0xf8) << 8) | ((g & 0xfc) << 3) | (b >> 3));
}

static inline uint32_t smol2d_argb8888(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
{
	return ((uint32_t)a << 24) | ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
}

/* The 16 bit ARGB formats: the top bits of each channel, truncated */
static inline uint16_t smol2d_argb4444(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((a & 0xf0) << 8) | ((r & 0xf0) << 4) | (g & 0xf0) |
			  (b >> 4));
}

static inline uint16_t smol2d_argb1555(uint8_t a, uint8_t r, uint8_t g, uint8_t b)
{
	return (uint16_t)(((a & 0x80) << 8) | ((r & 0xf8) << 7) | ((g & 0xf8) << 2) |
			  (b >> 3));
}

/* A colour as the pixel it is in a colourspace */
static inline uint32_t smol2d_colour_pixel(enum smol2d_colourspace cs,
					   const struct smol2d_colour *colour)
{
	uint8_t a = (uint8_t)(255 - colour->transparency);

	switch (cs) {
	case SMOL2D_CS_C8:
	case SMOL2D_CS_C8_EMULATED:
	case SMOL2D_CS_C8_PACKED:
		return colour->indexed.index;
	case SMOL2D_CS_RGB565:
		return smol2d_rgb565(colour->chunky.r, colour->chunky.g,
				     colour->chunky.b);
	case SMOL2D_CS_ARGB8888:
		return smol2d_argb8888(a, colour->chunky.r, colour->chunky.g,
				       colour->chunky.b);
	case SMOL2D_CS_ARGB4444:
		return smol2d_argb4444(a, colour->chunky.r, colour->chunky.g,
				       colour->chunky.b);
	case SMOL2D_CS_ARGB1555:
		return smol2d_argb1555(a, colour->chunky.r, colour->chunky.g,
				       colour->chunky.b);
	}

	return 0;
}

/*
 * The same helpers for any depth. bpp is bytes a pixel (1, 2 or 4), a pixel
 * is passed as a uint32_t, and every stride is in bytes. Buffers start on a
 * pixel boundary and strides are whole pixels.
 */
static inline void smol2d_px_fillrow(uint8_t *to, unsigned int n,
				     unsigned int bpp, uint32_t pixel)
{
	unsigned int i;

	switch (bpp) {
	case 1:
		smol2d_c8_set(to, (uint8_t)pixel, n);
		break;
	case 2:
		for (i = 0; i < n; i++)
			((uint16_t *)to)[i] = (uint16_t)pixel;
		break;
	case 4:
		for (i = 0; i < n; i++)
			((uint32_t *)to)[i] = pixel;
		break;
	}
}

static inline uint32_t smol2d_px_get(const uint8_t *from, unsigned int bpp)
{
	switch (bpp) {
	case 1:
		return *from;
	case 2:
		return *(const uint16_t *)from;
	case 4:
		return *(const uint32_t *)from;
	}

	return 0;
}

static inline void smol2d_px_put(uint8_t *to, unsigned int bpp, uint32_t pixel)
{
	switch (bpp) {
	case 1:
		*to = (uint8_t)pixel;
		break;
	case 2:
		*(uint16_t *)to = (uint16_t)pixel;
		break;
	case 4:
		*(uint32_t *)to = pixel;
		break;
	}
}

/*
 * Clip a rectangle to a surface, in place. False when nothing of it is left,
 * and then x, y, w and h are not to be trusted.
 */
static inline int smol2d_rect_clip(int *x, int *y, unsigned int *w,
				   unsigned int *h, unsigned int surfw,
				   unsigned int surfh)
{
	if (*x < 0) {
		if ((unsigned int)-*x >= *w)
			return 0;
		*w -= (unsigned int)-*x;
		*x = 0;
	}

	if (*y < 0) {
		if ((unsigned int)-*y >= *h)
			return 0;
		*h -= (unsigned int)-*y;
		*y = 0;
	}

	if ((unsigned int)*x >= surfw || (unsigned int)*y >= surfh)
		return 0;

	if (*w > surfw - (unsigned int)*x)
		*w = surfw - (unsigned int)*x;
	if (*h > surfh - (unsigned int)*y)
		*h = surfh - (unsigned int)*y;

	return *w && *h;
}

static inline void smol2d_px_fill_masked(uint8_t *dst, unsigned int dstw,
					 unsigned int dsth, unsigned int dststride,
					 unsigned int bpp, int x, int y,
					 unsigned int w, unsigned int h,
					 uint32_t pixel,
					 const struct smol2d_mask *mask)
{
	unsigned int row, col;

	if (!smol2d_rect_clip(&x, &y, &w, &h, dstw, dsth))
		return;

	for (row = 0; row < h; row++) {
		unsigned int dy = (unsigned int)y + row;
		uint8_t *to = dst + (size_t)dy * dststride + (size_t)x * bpp;

		if (!mask) {
			smol2d_px_fillrow(to, w, bpp, pixel);
			continue;
		}

		for (col = 0; col < w; col++) {
			if (smol2d_mask_bit(mask, (unsigned int)x + col, dy))
				smol2d_px_put(to + (size_t)col * bpp, bpp, pixel);
		}
	}
}

static inline void smol2d_px_fill(uint8_t *dst, unsigned int dstw, unsigned int dsth,
				  unsigned int dststride, unsigned int bpp,
				  int x, int y, unsigned int w, unsigned int h,
				  uint32_t pixel)
{
	smol2d_px_fill_masked(dst, dstw, dsth, dststride, bpp, x, y, w, h,
			      pixel, NULL);
}

/*
 * Blit a whole source onto a destination at x, y, leaving out source pixels
 * equal to key unless key is negative. Clipped to the destination.
 */
static inline void smol2d_px_blit(uint8_t *dst, unsigned int dstw, unsigned int dsth,
				  unsigned int dststride,
				  const uint8_t *src, unsigned int srcw,
				  unsigned int srch, unsigned int srcstride,
				  unsigned int bpp, unsigned int x, unsigned int y,
				  int key)
{
	unsigned int w, h, row, col;

	if (x >= dstw || y >= dsth)
		return;

	w = srcw < dstw - x ? srcw : dstw - x;
	h = srch < dsth - y ? srch : dsth - y;

	for (row = 0; row < h; row++) {
		const uint8_t *from = src + (size_t)row * srcstride;
		uint8_t *to = dst + (size_t)(y + row) * dststride + (size_t)x * bpp;

		if (key < 0) {
			memcpy(to, from, (size_t)w * bpp);
			continue;
		}

		for (col = 0; col < w; col++) {
			uint32_t p = smol2d_px_get(from + (size_t)col * bpp, bpp);

			if (p != (uint32_t)key)
				smol2d_px_put(to + (size_t)col * bpp, bpp, p);
		}
	}
}

/* smol2d_c8_blit_masked() for any depth */
static inline void smol2d_px_blit_masked(uint8_t *dst, unsigned int dstw,
					 unsigned int dsth, unsigned int dststride,
					 const uint8_t *src, unsigned int srcstride,
					 unsigned int sx, unsigned int sy,
					 unsigned int sw, unsigned int sh,
					 unsigned int bpp, int x, int y, int key,
					 unsigned int flip, enum smol2d_rop rop,
					 const struct smol2d_mask *mask)
{
	unsigned int skipx = 0, skipy = 0, w = sw, h = sh, row, col;

	if (!sw || !sh)
		return;

	if (x < 0) {
		if ((unsigned int)-x >= w)
			return;
		skipx = (unsigned int)-x;
		w -= skipx;
		x = 0;
	}

	if (y < 0) {
		if ((unsigned int)-y >= h)
			return;
		skipy = (unsigned int)-y;
		h -= skipy;
		y = 0;
	}

	if ((unsigned int)x >= dstw || (unsigned int)y >= dsth)
		return;

	if (w > dstw - (unsigned int)x)
		w = dstw - (unsigned int)x;
	if (h > dsth - (unsigned int)y)
		h = dsth - (unsigned int)y;

	for (row = 0; row < h; row++) {
		unsigned int dy = (unsigned int)y + row;
		unsigned int srow = skipy + row;
		const uint8_t *from;
		uint8_t *to = dst + (size_t)dy * dststride + (size_t)x * bpp;

		if (flip & SMOL2D_FLIP_Y)
			srow = sh - 1 - srow;

		from = src + (size_t)(sy + srow) * srcstride + (size_t)sx * bpp;

		for (col = 0; col < w; col++) {
			unsigned int scol = skipx + col;
			uint8_t *at = to + (size_t)col * bpp;
			uint32_t pixel;

			if (flip & SMOL2D_FLIP_X)
				scol = sw - 1 - scol;

			pixel = smol2d_px_get(from + (size_t)scol * bpp, bpp);

			if (key >= 0 && pixel == (uint32_t)key)
				continue;

			if (mask && !smol2d_mask_bit(mask, (unsigned int)x + col, dy))
				continue;

			smol2d_px_put(at, bpp,
				      smol2d_px_combine(smol2d_px_get(at, bpp), pixel,
							rop));
		}
	}
}

static inline void smol2d_px_copy(void *dst, unsigned int dstpitch,
				  const uint8_t *src, unsigned int srcpitch,
				  unsigned int w, unsigned int h, unsigned int bpp)
{
	unsigned int row;

	for (row = 0; row < h; row++)
		smol2d_c8_copyrun((uint8_t *)dst + (size_t)row * dstpitch,
				  src + (size_t)row * srcpitch, w * bpp);
}

/* smol2d_c8_copy_rot180() for any depth */
static inline void smol2d_px_copy_rot180(void *dst, unsigned int dstpitch,
					 const uint8_t *src, unsigned int srcpitch,
					 unsigned int w, unsigned int h,
					 unsigned int bpp)
{
	unsigned int row, col;

	for (row = 0; row < h; row++) {
		uint8_t *d = (uint8_t *)dst + (size_t)row * dstpitch;
		const uint8_t *s = src + (size_t)(h - 1 - row) * srcpitch +
				   (size_t)w * bpp;

		switch (bpp) {
		case 1:
			for (col = 0; col < w; col++)
				*d++ = *--s;
			break;
		case 2: {
			uint16_t *d16 = (uint16_t *)d;
			const uint16_t *s16 = (const uint16_t *)s;

			for (col = 0; col < w; col++)
				*d16++ = *--s16;
			break;
		}
		case 4: {
			uint32_t *d32 = (uint32_t *)d;
			const uint32_t *s32 = (const uint32_t *)s;

			for (col = 0; col < w; col++)
				*d32++ = *--s32;
			break;
		}
		}
	}
}

/*
 * Composing on the CPU, for a display without layers (a VNC server, a
 * window): an ARGB8888 layer over what is below, Porter and Duff's over.
 * Over an opaque destination (0x00RRGGBB, the top byte ignored) the result
 * is opaque; over another layer the alphas combine.
 */
static inline uint32_t smol2d_argb_over(uint32_t dst, uint32_t src)
{
	uint32_t sa = src >> 24, da, oa, r, g, b;

	if (sa == 255)
		return src;
	if (sa == 0)
		return dst;

	da = dst >> 24;
	if (da == 255) {
		uint32_t ia = 255 - sa;

		r = (((src >> 16) & 255) * sa + ((dst >> 16) & 255) * ia + 127) / 255;
		g = (((src >> 8) & 255) * sa + ((dst >> 8) & 255) * ia + 127) / 255;
		b = ((src & 255) * sa + (dst & 255) * ia + 127) / 255;

		return 0xff000000u | (r << 16) | (g << 8) | b;
	}

	/* Below is a layer: out = src + dst * (1 - sa), alpha and all */
	da = da * (255 - sa) / 255;
	oa = sa + da;
	r = (((src >> 16) & 255) * sa + ((dst >> 16) & 255) * da) / oa;
	g = (((src >> 8) & 255) * sa + ((dst >> 8) & 255) * da) / oa;
	b = ((src & 255) * sa + (dst & 255) * da) / oa;

	return (oa << 24) | (r << 16) | (g << 8) | b;
}

/* The same over an opaque frame, whose top byte is not alpha at all */
static inline uint32_t smol2d_argb_over_opaque(uint32_t dst, uint32_t src)
{
	return smol2d_argb_over(dst | 0xff000000u, src) & 0x00ffffffu;
}

/*
 * A layer over a 32bpp destination at x, y, clipped to it. opaque says what
 * the destination is: 0x00RRGGBB frame pixels (1) or another ARGB8888 layer
 * (0). Strides in bytes, as everywhere.
 */
static inline void smol2d_px_over(uint8_t *dst, unsigned int dstw,
				  unsigned int dsth, unsigned int dststride,
				  const uint8_t *src, unsigned int srcw,
				  unsigned int srch, unsigned int srcstride,
				  int x, int y, int opaque)
{
	unsigned int w = srcw, h = srch, row, col, sx = 0, sy = 0;
	int cx = x, cy = y;

	if (!smol2d_rect_clip(&cx, &cy, &w, &h, dstw, dsth))
		return;
	sx = (unsigned int)(cx - x);
	sy = (unsigned int)(cy - y);

	for (row = 0; row < h; row++) {
		const uint32_t *from = (const uint32_t *)(src + (size_t)(sy + row) * srcstride) + sx;
		uint32_t *to = (uint32_t *)(dst + (size_t)(cy + row) * dststride) + cx;

		for (col = 0; col < w; col++) {
			uint32_t p = from[col];

			if (!(p >> 24))
				continue;
			to[col] = opaque ? smol2d_argb_over_opaque(to[col], p) :
					   smol2d_argb_over(to[col], p);
		}
	}
}

/* A rectangle of one ARGB colour over a 32bpp destination, clipped */
static inline void smol2d_px_fill_over(uint8_t *dst, unsigned int dstw,
				       unsigned int dsth, unsigned int dststride,
				       int x, int y, unsigned int w, unsigned int h,
				       uint32_t argb, int opaque)
{
	unsigned int row, col;

	if (!smol2d_rect_clip(&x, &y, &w, &h, dstw, dsth))
		return;

	if ((argb >> 24) == 255 || ((argb >> 24) == 0 && !opaque)) {
		smol2d_px_fill(dst, dstw, dsth, dststride, 4, x, y, w, h,
			       opaque ? argb & 0x00ffffffu : argb);
		return;
	}

	for (row = 0; row < h; row++) {
		uint32_t *to = (uint32_t *)(dst + (size_t)(y + (int)row) * dststride) + x;

		for (col = 0; col < w; col++)
			to[col] = opaque ? smol2d_argb_over_opaque(to[col], argb) :
					   smol2d_argb_over(to[col], argb);
	}
}

/*
 * A coverage mask - one byte a pixel, how much of each pixel a shape covers,
 * which is what a font rasteriser makes - drawn in one colour over a 32bpp
 * destination, clipped. The colour's own alpha scales the coverage.
 */
static inline void smol2d_a8_over(uint8_t *dst, unsigned int dstw,
				  unsigned int dsth, unsigned int dststride,
				  const uint8_t *cov, unsigned int covw,
				  unsigned int covh, unsigned int covstride,
				  int x, int y, uint32_t argb, int opaque)
{
	unsigned int w = covw, h = covh, row, col, sx, sy;
	uint32_t ca = argb >> 24;
	int cx = x, cy = y;

	if (!smol2d_rect_clip(&cx, &cy, &w, &h, dstw, dsth))
		return;
	sx = (unsigned int)(cx - x);
	sy = (unsigned int)(cy - y);

	for (row = 0; row < h; row++) {
		const uint8_t *from = cov + (size_t)(sy + row) * covstride + sx;
		uint32_t *to = (uint32_t *)(dst + (size_t)(cy + row) * dststride) + cx;

		for (col = 0; col < w; col++) {
			uint32_t a = from[col] * ca / 255;
			uint32_t p;

			if (!a)
				continue;
			p = (a << 24) | (argb & 0x00ffffffu);
			to[col] = opaque ? smol2d_argb_over_opaque(to[col], p) :
					   smol2d_argb_over(to[col], p);
		}
	}
}

#endif /* __SMOL2D_H */
