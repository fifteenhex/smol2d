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

/*
 * Positions are signed: sprites come in from the left and the top, and a
 * source rectangle picks a frame out of a sheet rather than needing a texture
 * per frame. A zero sized source rectangle means the whole texture.
 */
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
 * A colour to fill with. transparency is how much of the colour is not there:
 * 0, which is what a colour left as { .chunky = { ... } } has, is opaque, and
 * SMOL2D_TRANSPARENT is nothing at all - the clear a layer that is composed
 * over something else wants most. It is spelt as transparency rather than
 * alpha so that opaque is the zero every existing colour already has. Only
 * the colourspaces with alpha in them keep it; the others are opaque whatever
 * it says. smol2d_colour_argb() makes one from the usual alpha.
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

/*
 * How a source pixel is combined with the one already there. Only the useful
 * few rather than all the minterms an Amiga blitter can do; XOR is worth
 * having on its own, since it is how a cursor or a rubber band is drawn and
 * undrawn without keeping a copy of the background.
 */
enum smol2d_rop {
	SMOL2D_ROP_COPY,
	SMOL2D_ROP_AND,
	SMOL2D_ROP_OR,
	SMOL2D_ROP_XOR,
};

#define SMOL2D_FLIP_X	(1u << 0)
#define SMOL2D_FLIP_Y	(1u << 1)

/*
 * What a pixel is. Everything in a session is one of these: the backbuffer,
 * every texture, the pixels handed to smol2d_tex_load() and the key given to
 * smol2d_tex_setkey(). A colour is given as a struct smol2d_colour and the
 * backend turns it into a pixel: indexed.index for C8, chunky.r/g/b for the
 * true colour spaces, with transparency where the space has alpha to put it
 * in and opaque where it has not.
 *
 * Alpha is carried, never blended. A blit copies the source's alpha into the
 * destination as it is, over whatever was there; nothing in smol2d composes
 * one thing over another. What alpha is for is the display, which composes
 * the layer it scans out over the layers below it - an overlay of a menu
 * over a game is a layer in an alpha colourspace, cleared to nothing where
 * the game shows through. So a blit of a half transparent sprite onto an
 * opaque backbuffer leaves a half transparent hole, and that is the right
 * thing for a layer: it is the hole that the display sees through.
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
	 * The same 8bit indexed colour, on hardware that cannot scan it out.
	 * C8 is a rare thing for a modern display controller to do -- a
	 * virtio-gpu, for one, will only make you a 32bpp buffer -- so the
	 * indexed surface is kept where it always was and expanded through the
	 * palette on the way to the screen instead.
	 *
	 * A program sees no difference from SMOL2D_CS_C8. It costs
	 * a palette lookup and a four byte write per pixel per frame, and it
	 * costs a real palette: changing one re-expands the screen rather than
	 * being a CLUT write the scanout picks up for free.
	 */
	SMOL2D_CS_C8_EMULATED,
	/*
	 * Emulated C8 where the other end of the display does the expanding.
	 * Only for a host that is known to understand it (smol68kctl's
	 * virtio-gpu does): the buffer handed to the kernel is not pixels but
	 * the changed rectangle, still 8 bits a pixel, behind a header and the
	 * palette -- see SMOL2D_C8P_MAGIC. Anything else shows it as noise.
	 *
	 * The host also scales. On a mode of at least 640x400 the backbuffer
	 * is half the mode each way and the host doubles it, so the guest
	 * moves a quarter of the pixels at a quarter of the size each.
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
 * Bring up the backend, owning the display: become DRM master, set the mode,
 * scan out our own buffers.
 *
 * Unless the environment says the display is somebody else's. A process that
 * owns the display (a daemon composing a UI layer and a video layer, say) can
 * hand an app one of its buffers instead, and then an unmodified app draws
 * into that:
 *
 *	SMOL2D_SURFACE_FD=<n>			an inherited dma-buf fd
 *	SMOL2D_SURFACE=<w>x<h>:<fourcc>:<stride>	640x480:RG16:1280
 *
 * With both set this is smol2d_init_surfaces() on that surface; the fourcc is
 * the four characters DRM spells it with (RG16, AR24, C8 with two spaces) and
 * the stride is in bytes.
 */
int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs);

/*
 * A surface somebody else created and is scanning out: a dma-buf fd, which
 * stays the caller's to close, and its geometry. fourcc is the DRM format of
 * the pixels in it, or 0 for the colourspace's own; it has to be one the
 * colourspace can be presented into, which is its own format, or RG16 for a
 * C8 session - the palette is applied on the way, as it is for a display
 * with no C8.
 */
struct smol2d_surface {
	int fd;
	unsigned int width, height;
	unsigned int stride;
	uint32_t fourcc;
};

/*
 * Draw into surfaces somebody else owns rather than the display. Nothing of
 * the display's is touched - no mastering, no mode, no flip, no vblank - and
 * present() is just the pass that gets the frame into the surface; the owner
 * leaves it on its plane and the display scans it out as it changes.
 *
 * A surface handed over like this is mapped cached, and the display reads
 * DRAM, so a backend writing it with the CPU brackets the writes with
 * DMA_BUF_IOCTL_SYNC (START and END, WRITE) or the pixels sit in the cache
 * and the panel keeps the old frame - while the program reads its own
 * pixels back and sees them. A 2D engine writing it has no such problem,
 * which is how the mistake hides until the engine is not there.
 *
 * One surface for now, so the frame is single buffered and may tear. The
 * list is the shape for what comes next: two surfaces, drawn into in turn,
 * and a way to tell the owner which one is ready - a call set up after init,
 * so that this does not change.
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

/*
 * For indexed colour modes set the palette. A true colour backend has no use
 * for one and accepts it without doing anything.
 */
int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette);

int smol2d_setclip(void *backend_cntx, const struct smol2d_rect *clip);

int smol2d_setmask(void *backend_cntx, const struct smol2d_mask *mask);

int smol2d_mask_create(void *backend_cntx, struct smol2d_mask **mask,
		       unsigned int width, unsigned int height);
void smol2d_mask_destroy(void *backend_cntx, struct smol2d_mask *mask);

/* Get a texture for the screen you should be building */
struct smol2d_tex *smol2d_getbackbuffer(void *backend_cntx);

/*
 * Ask for a backbuffer smaller than the display, which present() then scales
 * up to fill it.  A software renderer gets its frame rate back by drawing a
 * quarter of the pixels; where the machine has an engine that can scale - a
 * VEU on SH-Mobile - the stretch costs the CPU nothing at all, and overlaps
 * with drawing the next frame.
 *
 * Returns 0 if the backend will do it, in which case smol2d_getbackbuffer()
 * from then on is w by h, and -1 if it will not, in which case nothing has
 * changed and the caller should carry on at the display's own size.
 */
int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h);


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
 * Draw into a texture directly rather than loading it: its pixels, *stride
 * bytes a row, at the same place for as long as the texture lives. Then say
 * what changed with smol2d_tex_touch() -- on the backbuffer that is what goes
 * to the screen at the next present, as if a pipeline had drawn it.
 *
 * For a program that already builds a whole frame in memory of its own,
 * which then need not be copied in and blitted across every frame.
 */
uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride);
int smol2d_tex_touch(void *backend_cntx, struct smol2d_tex *tex,
		     const struct smol2d_rect *rect);

int smol2d_tex_clear(void *backend_cntx, struct smol2d_tex *tex, const struct smol2d_colour *colour);

/*
 * Pixels of a texture that a blit leaves out, or -1 for none. The key is a
 * raw pixel in the session's colourspace - an index, an RGB565 word, a 16 bit
 * ARGB word, or 0xAARRGGBB - compared exactly, and it has to fit in a
 * non-negative int, so an ARGB8888 key has alpha below 0x80. 0 is the usual
 * one there: it is what a transparent pixel in loaded data looks like. A key
 * is the only way a blit leaves pixels out; a transparent pixel without a key
 * is copied, transparency and all.
 */
int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key);

int smol2d_tex_renderto(void *backend_cntx, struct smol2d_tex *tex, struct smol2d_drawlist *drawlist);

/*
 * Which way round the finished frame goes onto the screen. Handhelds often have
 * the panel fitted upside down (the Miyoo Mini does), and on such a device there
 * is nothing above us to put it right: the panel will not scan itself round and
 * the display hardware has no mirror, so the turn has to be a pass over the
 * frame. Doing it here means an app draws the right way up and knows nothing
 * about it.
 *
 * 0 and 180 degrees, nothing else: a quarter turn changes the shape of the
 * frame, which is a different thing to ask for than this.
 */
int smol2d_setrotation(void *backend_cntx, unsigned int degrees);

/* Put the backbuffer onto the screen */

int smol2d_present(void *backend_cntx);

/*
 * Put the panel back on the first buffer of a handed-over ring, for giving the
 * screen to a program that knows nothing about the ring and will draw into that
 * buffer alone. A no-op when this owns the display or was handed a single
 * buffer.
 */
int smol2d_park(void *backend_cntx);

/*
 * Drawing described as data. The list is handed over once and made ready then;
 * per frame only the fields marked dynamic are written, through
 * smol2d_pipeline_params(), which hands back the pipeline's own copy of an op.
 * Whatever the backend can work out in advance it works out once.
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

uint64_t smol2d_getticks(void *backend_cntx);

int smol2d_setframerate(void *backend_cntx, unsigned int fps);

/*
 * Keys, as far as a game is concerned. The backends know them by different
 * numbers -- one reads a linux input device, the other asks SDL -- so this is
 * the small set that both can name and that a demo actually uses.
 */
enum smol2d_key {
	SMOL2D_KEY_OTHER = 0,
	SMOL2D_KEY_SPACE,
	SMOL2D_KEY_UP,
	SMOL2D_KEY_DOWN,
	SMOL2D_KEY_LEFT,
	SMOL2D_KEY_RIGHT,
	SMOL2D_KEY_ENTER,
	SMOL2D_KEY_ESC,
	/* what an action game binds: fire, run, strafe, the map, and
	   answering the are-you-sure question */
	SMOL2D_KEY_CTRL,
	SMOL2D_KEY_SHIFT,
	SMOL2D_KEY_ALT,
	SMOL2D_KEY_TAB,
	SMOL2D_KEY_Y,
	SMOL2D_KEY_N,
	/* the weapons, sidestepping on the keyboard, the screen size */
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
 * The next key that was pressed or let go: 1 if there was one, 0 if not.
 * Keys the list above has no name for come back as SMOL2D_KEY_OTHER rather
 * than being dropped, so waiting for "any key" still works.
 */
int smol2d_getkey(void *backend_cntx, enum smol2d_key *key, int *down);

/* 0 == non-blocking  */
int smol2d_waitkey(void *backend_cntx, unsigned int timeout);

/*
 * Input as events: every key, with what it says and where it is, and the
 * pointer. smol2d_getkey() is the few keys a game names; this is for a
 * program that has to pass the keyboard on - an emulator, a terminal, a
 * menu over either. A backend gives what its input has: a VNC viewer sends
 * X keysyms, evdev and smolinput have Linux key codes, SDL has both, and
 * each is filled in from the other where a key has an obvious twin
 * (smol2d_keys.h). Events and getkey() share one queue, so a program uses
 * one or the other.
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

/* Pack up and go home */
void smol2d_close(void *backend_cntx);

/* Helpers */

/*
 * Filling and copying runs of pixels.
 *
 * nolibc's memset is a byte at a time with an asm barrier in the loop to stop
 * the compiler making anything of it, and its memcpy and memmove are the same.
 * On a 68040 that is the slowest part of a frame by a long way: a screen's
 * worth measures about a megabyte a second, which is a couple of frames a
 * second before anything has been drawn.
 *
 * So under nolibc these go a long at a time, after squaring up the alignment,
 * which is four times fewer bus cycles on a 32 bit machine. With a real libc
 * they are memset and memcpy, which will be better than anything written here.
 * n is in bytes, so the any-depth copies use them too.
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
	/*
	 * Only worth widening when both ends can be, which is the usual case:
	 * rows of a texture and rows of a scanout buffer are both aligned, and
	 * their widths and pitches are multiples of four. Anything else goes a
	 * byte at a time rather than reading and writing across the grain.
	 */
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
 * The general blit: a rectangle of a source texture onto a destination, with
 * an optional colour key, an optional mask in destination coordinates, either
 * flip, and a raster op. Everything else is this with the arms it does not
 * need turned off.
 *
 * Flipping mirrors within the source rectangle, so the clipping has to be
 * counted in source columns and rows rather than folded into a pointer: a
 * sprite half off the left edge with FLIP_X showing has to drop the pixels
 * from the far end of its image, not the near one.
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

/*
 * The plain one: whole texture, no mask, no flip, straight copy. Written out
 * rather than being the general one with its arms off, so that a sprite with
 * no key is a memcpy a row.
 */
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
 * Indexed pixels to 32bpp, for scanning out C8 on hardware that has no C8.
 * `clut` is 256 entries of whatever the destination wants a pixel to look
 * like -- 0x00RRGGBB for the XRGB8888 every dumb buffer can do -- so the
 * caller decides the format and this only does the lookup.
 *
 * `dstpitch` is in bytes, as a dumb buffer reports it; `srcstride` in pixels,
 * which for an 8bit surface is the same thing.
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

/*
 * The same copy with the frame turned round: the last source row goes to the
 * first destination row, backwards. There is no memcpy to be had, so this is
 * worth a lot more cycles than the straight copy - about a pixel per iteration
 * against a row at a time - and it is why rotation is something a backend is
 * asked for rather than something it always does.
 */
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

/*
 * C8 out to a 16bpp scan-out buffer through a lookup table, because not every
 * display can scan indexed colour out itself - the SigmaStar GOP, for one, has
 * no C8 format at all, so the palette has to be applied here instead of by a
 * CRTC CLUT. Optionally turns the frame round on the way, so a device that needs
 * both pays for one pass and not two.
 */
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

/*
 * The same, scaled: a frame smaller than the display, stretched to fill it,
 * nearest neighbour.  A software renderer drawing a quarter of the pixels and
 * showing them full screen is the case this is for, and on a machine with an
 * engine - a GE, a VEU - the backend hands this to the hardware instead and
 * the CPU only does the palette.
 */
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

/*
 * The true colour sibling of the above: a 16bpp frame stretched to fill a
 * 16bpp scan-out buffer, nearest neighbour, no palette in the way.
 *
 * Same bargain as the C8 one - draw a quarter of the pixels and show them
 * full screen - and it matters more here, not less.  An indexed frame is one
 * byte a pixel and the stretch is most of the cost; a true colour one is two,
 * and anything composed on the CPU at the display's own size pays for every
 * pixel twice over, once to build the frame and once to present it.  A demo
 * compositing 1920x1080 by hand on a 2 GHz G5 spends more time moving pixels
 * than drawing them.
 */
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

/*
 * The same out to a 32bpp scan-out buffer. A surface with an alpha channel is
 * the usual reason to be here: miyoodaemon hands out an ARGB8888 layer when
 * something underneath it has to show through, and a program drawing indexed
 * colour - a 1996 software renderer, say - still has to land in it.
 */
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

/*
 * A rectangle of the frame through the same lookup tables, for a present that
 * moves only what changed: the source has a stride of its own here, which the
 * whole-frame copies above have no need of. No turning round - a turned frame
 * is copied whole.
 */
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
 * RGB565 out to a 32bpp scan-out buffer, opaque. The same situation as the
 * indexed copy above and for the same reason: the layer a program is handed has
 * an alpha channel when something underneath it has to show through, and a
 * program whose renderer produces 16 bit pixels - an emulator of a machine whose
 * video chip did - still has to land in it.
 *
 * The expansion replicates the top bits into the bottom ones rather than shifting
 * and leaving zeros, so that white comes out white: 0x1f becomes 0xff and not
 * 0xf8, and a ramp stays a ramp.
 *
 * Each row is copied into a buffer on the stack before being converted, which
 * looks like pointless work and is worth about thirty milliseconds a frame on the
 * SigmaStar: the source is a dumb buffer so that the engine can reach it, which
 * means it is uncached, and reading it two bytes at a time is one bus transaction
 * per pixel. memcpy reads it in bursts; the arithmetic then happens in cache.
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

/*
 * The 16 bit ARGB words: the top bits of each channel, cut rather than
 * rounded, which is what the lookup from a loaded 8 bit image would do too.
 */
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
 * The same helpers again for any depth. bpp is bytes a pixel, 1, 2 or 4, a
 * pixel is passed around as a uint32_t whatever its depth, and every stride
 * is in bytes - a buffer the display or a 2D engine gave out has rows padded
 * to whatever it likes, so the row length is never assumed to be the width.
 * A stride is a whole number of pixels, though, and a buffer starts on a
 * pixel boundary: the pixels are read and written as the words they are.
 * The C8 helpers above are the one byte case written out straight, and they
 * stay as they are for the backends that only do C8.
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

/*
 * The general blit again for any depth: smol2d_c8_blit_masked() with the
 * pixels read and written as the words they are. The same clipping in source
 * columns and rows, for the same reason - a flipped sprite half off the edge
 * loses the far end of its image.
 */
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

/*
 * The copy turned round, as smol2d_c8_copy_rot180() but for any depth: a
 * pixel per iteration again, read backwards, which is the pass a 2D engine
 * is worth having for.
 */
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
 * Composing, for a display that is software.
 *
 * Everything above carries alpha and never blends, because a display with
 * layers composes them. Some displays have no layers: a VNC server sends one
 * picture, and a window on somebody's desktop is one texture. There the
 * composing is a pass on the CPU, and these are it - an ARGB8888 layer over
 * whatever is below, which is what a plane would have done.
 *
 * "Over" is Porter and Duff's: the layer's alpha says how much of it covers
 * the pixel, and what shows through is the rest of what was there. Below an
 * opaque destination (a game's frame, 0x00RRGGBB with the top byte ignored)
 * the result is opaque; below another layer the alphas combine, so a menu
 * can be built up in a layer of its own and composed once.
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
