#include <SDL3/SDL.h>

#include <smol2d.h>
#include <smol2d_keys.h>

#include "show.h"

#define DEFAULT_WIDTH	640
#define DEFAULT_HEIGHT	480

struct sdl_tex {
	struct smol2d_tex tex;
	SDL_Surface *surface;
	bool builtin;
};

struct sdl_backend {
	SDL_Window *window;
	enum smol2d_colourspace cs;
	SDL_PixelFormat format;
	unsigned int bpp;
	struct sdl_tex backbuffer;
	SDL_Palette *palette;		/* C8 only */
	struct smol2d_rect clip;
	bool hasclip;
	const struct smol2d_mask *mask;
	Uint64 start;
	Uint64 period;
	Uint64 nextframe;
	bool closing;

	/* keys that have happened and not been asked for yet */
	struct {
		enum smol2d_key key;
		int down;
	} keys[32];
	unsigned int head, tail;
	struct show *show;

	/* smol2d_getevent(): every key and the mouse, for a program that
	   passes them on. A program that asks for these has its own use for
	   Escape, which then no longer closes the window. */
	struct smol2d_event events[256];
	unsigned int ehead, etail;
	bool events_used;
	unsigned int buttons;
	SDL_AudioStream *audio;
	double audio_rate;
};

static bool showpump(void *cntx);

static void getsize(int *width, int *height)
{
	const char *size = SDL_getenv("SMOL2D_SDL_SIZE");
	int w, h;

	if (size && SDL_sscanf(size, "%dx%d", &w, &h) == 2 && w > 0 && h > 0) {
		*width = w;
		*height = h;
		return;
	}

	*width = DEFAULT_WIDTH;
	*height = DEFAULT_HEIGHT;
}

static int fail(void)
{
	SDL_LogError(SDL_LOG_CATEGORY_VIDEO, "smol2d: %s", SDL_GetError());
	return -1;
}

/*
 * The same pixels SDL calls them: RGB565 is the packed native endian 5:6:5
 * word and ARGB8888 the 0xAARRGGBB one, so a raw smol2d pixel is a raw SDL
 * pixel and keys and fill colours go straight through.
 */
static SDL_PixelFormat pixelformat(enum smol2d_colourspace cs)
{
	switch (cs) {
	/* a window has no CLUT to speak of: every indexed space is one here */
	case SMOL2D_CS_C8_EMULATED:
	case SMOL2D_CS_C8_PACKED:
	case SMOL2D_CS_C8:
		return SDL_PIXELFORMAT_INDEX8;
	case SMOL2D_CS_RGB565:
		return SDL_PIXELFORMAT_RGB565;
	case SMOL2D_CS_ARGB8888:
		return SDL_PIXELFORMAT_ARGB8888;
	case SMOL2D_CS_ARGB4444:
		return SDL_PIXELFORMAT_ARGB4444;
	case SMOL2D_CS_ARGB1555:
		return SDL_PIXELFORMAT_ARGB1555;
	}

	return SDL_PIXELFORMAT_UNKNOWN;
}

/* Textures share the backbuffer's palette, so C8 blits stay index to index */
static int textureinit(const struct sdl_backend *be, struct sdl_tex *sdltex,
		       SDL_Palette *palette, unsigned int width, unsigned int height)
{
	sdltex->surface = SDL_CreateSurface((int)width, (int)height, be->format);
	if (!sdltex->surface)
		return fail();

	if (palette && !SDL_SetSurfacePalette(sdltex->surface, palette)) {
		SDL_DestroySurface(sdltex->surface);
		sdltex->surface = NULL;
		return fail();
	}

	/*
	 * A blit carries alpha across rather than blending with it, as the
	 * DRM backend's engine and software paths both do; SDL would blend an
	 * ARGB surface by default.
	 */
	SDL_SetSurfaceBlendMode(sdltex->surface, SDL_BLENDMODE_NONE);

	sdltex->tex.w = width;
	sdltex->tex.h = height;
	return 0;
}

int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs)
{
	struct sdl_backend *be;
	int width, height;

	if (!backend_cntx)
		return -1;

	if (pixelformat(cs) == SDL_PIXELFORMAT_UNKNOWN) {
		SDL_SetError("unknown colourspace %d", (int)cs);
		return fail();
	}

	if (!SDL_Init(SDL_INIT_VIDEO))
		return fail();

	be = SDL_calloc(1, sizeof(*be));
	if (!be)
		goto err_quit;

	getsize(&width, &height);

	be->start = SDL_GetTicksNS();
	if (smol2d_cs_indexed(cs))
		cs = SMOL2D_CS_C8;
	be->cs = cs;
	be->format = pixelformat(cs);
	be->bpp = smol2d_cs_bpp(cs);

	be->window = SDL_CreateWindow("smol2d", width, height, 0);
	if (!be->window)
		goto err_free;

	if (textureinit(be, &be->backbuffer, NULL, (unsigned int)width,
			(unsigned int)height))
		goto err_window;
	be->backbuffer.builtin = true;

	if (cs == SMOL2D_CS_C8) {
		be->palette = SDL_CreateSurfacePalette(be->backbuffer.surface);
		if (!be->palette)
			goto err_surface;
	}

	/* nothing if SMOL2D_SHOW is unset, and it is never fatal */
	be->show = show_open(be->backbuffer.surface, showpump, be);

	*backend_cntx = be;
	return 0;

err_surface:
	SDL_DestroySurface(be->backbuffer.surface);
err_window:
	SDL_DestroyWindow(be->window);
err_free:
	SDL_free(be);
err_quit:
	SDL_Quit();
	return fail();
}

/*
 * A surface somebody else is scanning out is a thing a display has; the
 * window is SDL's and there is nothing to hand over.
 */
int smol2d_init_surfaces(void **backend_cntx, enum smol2d_colourspace cs,
			 const struct smol2d_surface *surfaces,
			 unsigned int nsurfaces)
{
	(void)backend_cntx;
	(void)cs;
	(void)surfaces;
	(void)nsurfaces;

	SDL_SetError("the SDL backend has no surfaces of anybody else's to draw into");
	return fail();
}

int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette)
{
	struct sdl_backend *be = backend_cntx;
	SDL_Color colours[256];
	int i;

	if (!be || !palette)
		return -1;

	/* nothing in a true colour frame is looked up */
	if (!be->palette)
		return 0;

	for (i = 0; i < 256; i++) {
		colours[i].r = palette->colours[i].r;
		colours[i].g = palette->colours[i].g;
		colours[i].b = palette->colours[i].b;
		colours[i].a = SDL_ALPHA_OPAQUE;
	}

	if (!SDL_SetPaletteColors(be->palette, colours, 0, 256))
		return fail();

	return 0;
}

/*
 * The window is the right way up, and an app developed against this backend
 * wants to see what it drew rather than a compensation for a panel that is not
 * here. Asking for the turn is not an error, it just does not happen.
 */
/* The window is its own size; SDL would scale, but nothing asks it to yet */
int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	(void)backend_cntx;
	(void)w;
	(void)h;
	return -1;
}

int smol2d_setrotation(void *backend_cntx, unsigned int degrees)
{
	if (!backend_cntx)
		return -1;

	return (degrees == 0 || degrees == 180) ? 0 : -1;
}

struct smol2d_tex *smol2d_getbackbuffer(void *backend_cntx)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return NULL;

	return &be->backbuffer.tex;
}

int smol2d_tex_create(void *backend_cntx, struct smol2d_tex **tex,
		      unsigned int width, unsigned int height)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex *sdltex;

	if (!be || !tex || !width || !height)
		return -1;

	sdltex = SDL_calloc(1, sizeof(*sdltex));
	if (!sdltex)
		return fail();

	if (textureinit(be, sdltex, be->palette, width, height)) {
		SDL_free(sdltex);
		return -1;
	}

	*tex = &sdltex->tex;
	return 0;
}

void smol2d_tex_destroy(void *backend_cntx, struct smol2d_tex *tex)
{
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;

	(void)backend_cntx;

	if (!sdltex || sdltex->builtin)
		return;

	SDL_DestroySurface(sdltex->surface);
	SDL_free(sdltex);
}

int smol2d_tex_load(void *backend_cntx, struct smol2d_tex *tex, const uint8_t *pixels)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;
	unsigned int y;

	if (!be || !sdltex || !pixels)
		return -1;

	for (y = 0; y < sdltex->tex.h; y++)
		SDL_memcpy((uint8_t *)sdltex->surface->pixels + y * sdltex->surface->pitch,
			   pixels + (size_t)y * sdltex->tex.w * be->bpp,
			   (size_t)sdltex->tex.w * be->bpp);

	show_call(be->show, sdltex->surface, SHOW_LOAD, 0, 0,
		  sdltex->tex.w, sdltex->tex.h);

	return 0;
}

uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride)
{
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;

	(void)backend_cntx;

	if (!sdltex || !stride)
		return NULL;

	*stride = (unsigned int)sdltex->surface->pitch;
	return sdltex->surface->pixels;
}

int smol2d_tex_touch(void *backend_cntx, struct smol2d_tex *tex,
		     const struct smol2d_rect *rect)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;

	if (!sdltex || !rect)
		return -1;

	if (be)
		show_call(be->show, sdltex->surface, SHOW_LOAD, rect->x, rect->y,
			  rect->w, rect->h);
	return 0;
}

int smol2d_setclip(void *backend_cntx, const struct smol2d_rect *clip)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return -1;

	be->hasclip = clip != NULL;
	if (clip)
		be->clip = *clip;

	return 0;
}


int smol2d_mask_create(void *backend_cntx, struct smol2d_mask **mask,
		       unsigned int width, unsigned int height)
{
	struct smol2d_mask *m;
	unsigned int stride;

	if (!backend_cntx || !mask || !width || !height)
		return -1;

	m = SDL_calloc(1, sizeof(*m));
	if (!m)
		return -1;

	stride = (width + 7) / 8;

	m->bits = SDL_calloc(stride, height);
	if (!m->bits) {
		SDL_free(m);
		return -1;
	}

	m->w = width;
	m->h = height;
	m->stride = stride;

	*mask = m;
	return 0;
}

void smol2d_mask_destroy(void *backend_cntx, struct smol2d_mask *mask)
{
	(void)backend_cntx;

	if (!mask)
		return;

	SDL_free(mask->bits);
	SDL_free(mask);
}

int smol2d_setmask(void *backend_cntx, const struct smol2d_mask *mask)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return -1;

	be->mask = mask;

	return 0;
}

int smol2d_tex_clear(void *backend_cntx, struct smol2d_tex *tex, const struct smol2d_colour *colour)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;
	SDL_Rect rect;
	uint32_t pixel;

	if (!be || !sdltex || !colour)
		return -1;

	pixel = smol2d_colour_pixel(be->cs, colour);

	if (be->hasclip) {
		rect.x = be->clip.x;
		rect.y = be->clip.y;
		rect.w = (int)be->clip.w;
		rect.h = (int)be->clip.h;
	} else {
		rect.x = 0;
		rect.y = 0;
		rect.w = sdltex->surface->w;
		rect.h = sdltex->surface->h;
	}

	if (be->mask) {
		if (!SDL_LockSurface(sdltex->surface))
			return fail();

		smol2d_px_fill_masked(sdltex->surface->pixels,
				      (unsigned int)sdltex->surface->w,
				      (unsigned int)sdltex->surface->h,
				      (unsigned int)sdltex->surface->pitch,
				      be->bpp, rect.x, rect.y,
				      (unsigned int)rect.w, (unsigned int)rect.h,
				      pixel, be->mask);

		SDL_UnlockSurface(sdltex->surface);
		show_call(be->show, sdltex->surface, SHOW_MASK, rect.x, rect.y,
			  (unsigned int)rect.w, (unsigned int)rect.h);
		return 0;
	}

	if (!SDL_FillSurfaceRect(sdltex->surface, be->hasclip ? &rect : NULL, pixel))
		return fail();

	show_call(be->show, sdltex->surface, SHOW_CLEAR, rect.x, rect.y,
		  (unsigned int)rect.w, (unsigned int)rect.h);
	return 0;
}

int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;

	if (!be || !sdltex)
		return -1;

	/* a key is a pixel, and a pixel has only so many bits */
	if (key >= 0 && be->bpp < 4 && (unsigned int)key >> (be->bpp * 8))
		return -1;

	if (!SDL_SetSurfaceColorKey(sdltex->surface, key >= 0, key < 0 ? 0 : (Uint32)key))
		return fail();

	return 0;
}

/*
 * A source rectangle of nothing means the whole texture. Whatever it says, it
 * has to be inside the texture: a pipeline that would read past the end of one
 * is refused when it is made ready rather than when it runs.
 */
static int resolvefrom(struct smol2d_rect *to, const struct smol2d_rect *from,
		       unsigned int w, unsigned int h)
{
	if (!from->w || !from->h) {
		to->x = 0;
		to->y = 0;
		to->w = w;
		to->h = h;
		return 0;
	}

	if (from->x < 0 || from->y < 0 ||
	    (unsigned int)from->x + from->w > w || (unsigned int)from->y + from->h > h)
		return -1;

	*to = *from;
	return 0;
}

/* Read back rather than remembered, so setting a key later still takes */
static int texkey(const struct sdl_tex *tex)
{
	Uint32 key;

	if (!SDL_SurfaceHasColorKey(tex->surface) ||
	    !SDL_GetSurfaceColorKey(tex->surface, &key))
		return -1;

	return (int)key;
}

/*
 * A sprite with a flip on it: SDL has no flip in a blit, so that one is the
 * header's general blit over the locked pixels, the way the pipeline does it.
 */
static int flippedblit(const struct sdl_backend *be, struct sdl_tex *dst,
		       const struct sdl_tex *src, const struct smol2d_rect *from,
		       int x, int y, unsigned int flip)
{
	if (!SDL_LockSurface(dst->surface))
		return fail();

	if (!SDL_LockSurface(src->surface)) {
		SDL_UnlockSurface(dst->surface);
		return fail();
	}

	if (be->bpp == 1)
		smol2d_c8_blit_masked(dst->surface->pixels,
				      (unsigned int)dst->surface->w,
				      (unsigned int)dst->surface->h,
				      (unsigned int)dst->surface->pitch,
				      src->surface->pixels,
				      (unsigned int)src->surface->pitch,
				      (unsigned int)from->x, (unsigned int)from->y,
				      from->w, from->h, x, y, texkey(src), flip,
				      SMOL2D_ROP_COPY, NULL);
	else
		smol2d_px_blit_masked(dst->surface->pixels,
				      (unsigned int)dst->surface->w,
				      (unsigned int)dst->surface->h,
				      (unsigned int)dst->surface->pitch,
				      src->surface->pixels,
				      (unsigned int)src->surface->pitch,
				      (unsigned int)from->x, (unsigned int)from->y,
				      from->w, from->h, be->bpp, x, y, texkey(src),
				      flip, SMOL2D_ROP_COPY, NULL);

	SDL_UnlockSurface(src->surface);
	SDL_UnlockSurface(dst->surface);

	return 0;
}

int smol2d_tex_renderto(void *backend_cntx, struct smol2d_tex *tex, struct smol2d_drawlist *drawlist)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex *sdltex = (struct sdl_tex *)tex;
	unsigned int i;

	if (!be || !sdltex || !drawlist)
		return -1;

	for (i = 0; i < drawlist->nsprites; i++) {
		const struct smol2d_sprite *sprite = drawlist->sprites[i];
		struct sdl_tex *src;
		struct smol2d_rect from;
		SDL_Rect srcrect, dstrect;

		if (!sprite || !sprite->tex)
			continue;

		src = (struct sdl_tex *)sprite->tex;

		if (resolvefrom(&from, &sprite->from, (unsigned int)src->surface->w,
				(unsigned int)src->surface->h))
			continue;

		srcrect.x = from.x;
		srcrect.y = from.y;
		srcrect.w = (int)from.w;
		srcrect.h = (int)from.h;
		dstrect.x = sprite->x;
		dstrect.y = sprite->y;
		dstrect.w = (int)from.w;
		dstrect.h = (int)from.h;

		if (sprite->flip) {
			if (flippedblit(be, sdltex, src, &from, sprite->x, sprite->y,
					sprite->flip))
				return -1;
		} else if (!SDL_BlitSurface(src->surface, &srcrect, sdltex->surface,
					    &dstrect)) {
			return fail();
		}

		show_call(be->show, sdltex->surface, SHOW_BLIT, sprite->x, sprite->y,
			  from.w, from.h);
	}

	return 0;
}

/* the few a game names, out of everything SDL can report */
static enum smol2d_key whichkey(SDL_Keycode code)
{
	switch (code) {
	case SDLK_SPACE:
		return SMOL2D_KEY_SPACE;
	case SDLK_UP:
		return SMOL2D_KEY_UP;
	case SDLK_DOWN:
		return SMOL2D_KEY_DOWN;
	case SDLK_LEFT:
		return SMOL2D_KEY_LEFT;
	case SDLK_RIGHT:
		return SMOL2D_KEY_RIGHT;
	case SDLK_RETURN:
	case SDLK_KP_ENTER:
		return SMOL2D_KEY_ENTER;
	case SDLK_ESCAPE:
		return SMOL2D_KEY_ESC;
	case SDLK_LCTRL:
	case SDLK_RCTRL:
		return SMOL2D_KEY_CTRL;
	case SDLK_LSHIFT:
	case SDLK_RSHIFT:
		return SMOL2D_KEY_SHIFT;
	case SDLK_LALT:
	case SDLK_RALT:
		return SMOL2D_KEY_ALT;
	case SDLK_TAB:
		return SMOL2D_KEY_TAB;
	case SDLK_Y:
		return SMOL2D_KEY_Y;
	case SDLK_N:
		return SMOL2D_KEY_N;
	case SDLK_0 ... SDLK_9:
		return (enum smol2d_key)(SMOL2D_KEY_0 + (code - SDLK_0));
	case SDLK_COMMA:
		return SMOL2D_KEY_COMMA;
	case SDLK_PERIOD:
		return SMOL2D_KEY_PERIOD;
	case SDLK_MINUS:
	case SDLK_KP_MINUS:
		return SMOL2D_KEY_MINUS;
	case SDLK_EQUALS:
	case SDLK_KP_PLUS:
		return SMOL2D_KEY_EQUALS;
	default:
		return SMOL2D_KEY_OTHER;
	}
}

/*
 * Events arrive when SDL feels like handing them over, which is not when the
 * app asks, so they wait here until it does. The oldest goes first, and if the
 * app is not keeping up the oldest is what gets dropped.
 */
static void remember(struct sdl_backend *be, const SDL_Event *event)
{
	unsigned int next = (be->head + 1) % SDL_arraysize(be->keys);

	be->keys[be->head].key = whichkey(event->key.key);
	be->keys[be->head].down = event->type == SDL_EVENT_KEY_DOWN;
	be->head = next;

	if (be->head == be->tail)
		be->tail = (be->tail + 1) % SDL_arraysize(be->keys);
}

/* An SDL key as an X keysym: printable keys are their own character */
static uint32_t sdlkeysym(SDL_Keycode k)
{
	switch (k) {
	case SDLK_ESCAPE: return 0xff1b;
	case SDLK_RETURN: return 0xff0d;
	case SDLK_BACKSPACE: return 0xff08;
	case SDLK_TAB: return 0xff09;
	case SDLK_DELETE: return 0xffff;
	case SDLK_INSERT: return 0xff63;
	case SDLK_HOME: return 0xff50;
	case SDLK_END: return 0xff57;
	case SDLK_PAGEUP: return 0xff55;
	case SDLK_PAGEDOWN: return 0xff56;
	case SDLK_UP: return 0xff52;
	case SDLK_DOWN: return 0xff54;
	case SDLK_LEFT: return 0xff51;
	case SDLK_RIGHT: return 0xff53;
	case SDLK_LSHIFT: return 0xffe1;
	case SDLK_RSHIFT: return 0xffe2;
	case SDLK_LCTRL: return 0xffe3;
	case SDLK_RCTRL: return 0xffe4;
	case SDLK_LALT: return 0xffe9;
	case SDLK_RALT: return 0xffea;
	case SDLK_LGUI: return 0xffeb;
	case SDLK_RGUI: return 0xffec;
	case SDLK_CAPSLOCK: return 0xffe5;
	case SDLK_PAUSE: return 0xff13;
	case SDLK_PRINTSCREEN: return 0xff61;
	case SDLK_KP_ENTER: return 0xff8d;
	case SDLK_KP_PLUS: return 0xffab;
	case SDLK_KP_MINUS: return 0xffad;
	case SDLK_KP_MULTIPLY: return 0xffaa;
	case SDLK_KP_DIVIDE: return 0xffaf;
	case SDLK_KP_PERIOD: return 0xffae;
	case SDLK_KP_0: return 0xffb0;
	case SDLK_KP_1: case SDLK_KP_2: case SDLK_KP_3: case SDLK_KP_4: case SDLK_KP_5:
	case SDLK_KP_6: case SDLK_KP_7: case SDLK_KP_8: case SDLK_KP_9:
		return 0xffb1 + (uint32_t)(k - SDLK_KP_1);
	}
	if (k >= SDLK_F1 && k <= SDLK_F12)
		return 0xffbe + (uint32_t)(k - SDLK_F1);
	if (k >= 0x20 && k < 0x7f)
		return (uint32_t)k;
	return 0;
}

static void eventpush(struct sdl_backend *be, const struct smol2d_event *ev)
{
	be->events[be->ehead] = *ev;
	be->ehead = (be->ehead + 1) % SDL_arraysize(be->events);
	if (be->ehead == be->etail)
		be->etail = (be->etail + 1) % SDL_arraysize(be->events);
}

/* The window's pixels to the backbuffer's, which differ once it is scaled */
static void tobackbuffer(const struct sdl_backend *be, float wx, float wy, int *x, int *y)
{
	int ww = 1, wh = 1;

	SDL_GetWindowSize(be->window, &ww, &wh);
	*x = (int)(wx * (float)be->backbuffer.tex.w / (float)(ww > 0 ? ww : 1));
	*y = (int)(wy * (float)be->backbuffer.tex.h / (float)(wh > 0 ? wh : 1));
}

static void rememberevent(struct sdl_backend *be, const SDL_Event *event)
{
	struct smol2d_event ev = { 0 };
	unsigned int bit = 0;

	switch (event->type) {
	case SDL_EVENT_KEY_DOWN:
	case SDL_EVENT_KEY_UP:
		ev.type = SMOL2D_EV_KEY;
		ev.down = event->type == SDL_EVENT_KEY_DOWN;
		ev.keysym = sdlkeysym(event->key.key);
		ev.code = smol2d_keysym_code(ev.keysym);
		/* what the key says with Shift, as a VNC viewer would send it */
		if (ev.code && (event->key.mod & SDL_KMOD_SHIFT) && smol2d_code_keysym(ev.code, 1))
			ev.keysym = smol2d_code_keysym(ev.code, 1);
		if (!ev.keysym && !ev.code)
			return;
		break;
	case SDL_EVENT_MOUSE_MOTION:
		ev.type = SMOL2D_EV_POINTER;
		if (SDL_GetWindowRelativeMouseMode(be->window)) {
			ev.relative = 1;
			ev.x = (int)event->motion.xrel;
			ev.y = (int)event->motion.yrel;
		} else {
			tobackbuffer(be, event->motion.x, event->motion.y, &ev.x, &ev.y);
		}
		break;
	case SDL_EVENT_MOUSE_BUTTON_DOWN:
	case SDL_EVENT_MOUSE_BUTTON_UP:
		if (event->button.button == SDL_BUTTON_LEFT)
			bit = SMOL2D_BUTTON_LEFT;
		else if (event->button.button == SDL_BUTTON_MIDDLE)
			bit = SMOL2D_BUTTON_MIDDLE;
		else if (event->button.button == SDL_BUTTON_RIGHT)
			bit = SMOL2D_BUTTON_RIGHT;
		if (event->type == SDL_EVENT_MOUSE_BUTTON_DOWN)
			be->buttons |= bit;
		else
			be->buttons &= ~bit;
		ev.type = SMOL2D_EV_POINTER;
		if (SDL_GetWindowRelativeMouseMode(be->window))
			ev.relative = 1;
		else
			tobackbuffer(be, event->button.x, event->button.y, &ev.x, &ev.y);
		break;
	case SDL_EVENT_MOUSE_WHEEL: {
		/* a notch is a press and a release, as RFB has it */
		float mx, my;

		ev.type = SMOL2D_EV_POINTER;
		SDL_GetMouseState(&mx, &my);
		tobackbuffer(be, mx, my, &ev.x, &ev.y);
		ev.relative = SDL_GetWindowRelativeMouseMode(be->window);
		if (ev.relative)
			ev.x = ev.y = 0;
		ev.buttons = be->buttons | (event->wheel.y > 0 ? SMOL2D_BUTTON_WHEELUP :
					    SMOL2D_BUTTON_WHEELDOWN);
		eventpush(be, &ev);
		ev.buttons = be->buttons;
		eventpush(be, &ev);
		return;
	}
	case SDL_EVENT_QUIT:
	case SDL_EVENT_WINDOW_CLOSE_REQUESTED:
		ev.type = SMOL2D_EV_QUIT;
		break;
	default:
		return;
	}
	if (ev.type == SMOL2D_EV_POINTER)
		ev.buttons = be->buttons;
	eventpush(be, &ev);
}

static bool takeevent(struct sdl_backend *be, const SDL_Event *event)
{
	/* show's own keys, and its window closing, are not the app's business */
	if (show_key(be->show, event))
		return false;

	rememberevent(be, event);

	if (event->type == SDL_EVENT_QUIT ||
	    event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED)
		be->closing = true;

	if (event->type != SDL_EVENT_KEY_DOWN && event->type != SDL_EVENT_KEY_UP)
		return false;

	remember(be, event);

	if (event->type != SDL_EVENT_KEY_DOWN)
		return false;

	if (event->key.key == SDLK_ESCAPE && !be->events_used)
		be->closing = true;

	return true;
}

static bool drainevents(struct sdl_backend *be)
{
	SDL_Event event;
	bool key = false;

	SDL_PumpEvents();

	while (SDL_PeepEvents(&event, 1, SDL_GETEVENT,
			      SDL_EVENT_FIRST, SDL_EVENT_LAST) > 0)
		key |= takeevent(be, &event);

	return key;
}

/*
 * A made ready pipeline. The op list is copied in and what the backend can
 * settle in advance is settled here: where each target's pixels are, how big
 * it is and how long a row is. Running it does none of that again, so a frame
 * costs the dynamic fields the caller wrote and the paint itself.
 *
 * Holding on to the pixel pointer means the target has to keep it, which is
 * true of the plain surfaces this backend makes but not of ones SDL wants
 * locked, so those are turned away when the pipeline is made ready.
 */
struct pipeline_op {
	uint8_t *pixels;
	unsigned int w, h;
	unsigned int stride;
	unsigned int bpp;
	const SDL_Surface *surface;	/* only so show can tell targets apart */

	/* blits: where the source is and which part of it is wanted */
	const struct sdl_tex *srctex;
	const uint8_t *src;
	unsigned int srcstride;
	struct smol2d_rect from;
};

struct smol2d_pipeline {
	struct smol2d_op *ops;
	struct pipeline_op *ready;
	unsigned int nops;
};

/*
 * Where an op's surfaces are now. Worked out again on every run: a resize
 * replaces the backbuffer's surface.
 */
static int ready_op(struct pipeline_op *r, const struct smol2d_op *op)
{
	const struct sdl_tex *dst = (const struct sdl_tex *)op->dst;

	if (!dst || SDL_MUSTLOCK(dst->surface))
		return -1;

	r->pixels = dst->surface->pixels;
	r->w = (unsigned int)dst->surface->w;
	r->h = (unsigned int)dst->surface->h;
	r->stride = (unsigned int)dst->surface->pitch;
	r->bpp = SDL_BYTESPERPIXEL(dst->surface->format);
	r->surface = dst->surface;

	switch (op->type) {
	case SMOL2D_OP_FILL:
		return 0;
	case SMOL2D_OP_BLIT: {
		const struct sdl_tex *src = (const struct sdl_tex *)op->blit.src;

		if (!src || SDL_MUSTLOCK(src->surface) ||
		    resolvefrom(&r->from, &op->blit.from,
				(unsigned int)src->surface->w,
				(unsigned int)src->surface->h))
			return -1;

		r->srctex = src;
		r->src = src->surface->pixels;
		r->srcstride = (unsigned int)src->surface->pitch;
		return 0;
	}
	default:
		return -1;
	}
}

int smol2d_pipeline_create(void *backend_cntx, const struct smol2d_op *ops,
			   unsigned int nops, struct smol2d_pipeline **pipeline)
{
	struct smol2d_pipeline *p;
	unsigned int i;

	if (!backend_cntx || !pipeline || (!ops && nops))
		return -1;

	p = SDL_calloc(1, sizeof(*p));
	if (!p)
		return -1;

	p->ops = SDL_calloc(nops ? nops : 1, sizeof(*p->ops));
	p->ready = SDL_calloc(nops ? nops : 1, sizeof(*p->ready));
	if (!p->ops || !p->ready) {
		smol2d_pipeline_destroy(backend_cntx, p);
		return -1;
	}

	if (nops)
		SDL_memcpy(p->ops, ops, nops * sizeof(*ops));
	p->nops = nops;

	for (i = 0; i < nops; i++)
		if (ready_op(&p->ready[i], &ops[i]))
			goto err;

	*pipeline = p;
	return 0;

err:
	smol2d_pipeline_destroy(backend_cntx, p);
	return -1;
}

struct smol2d_op *smol2d_pipeline_params(struct smol2d_pipeline *pipeline, unsigned int op)
{
	if (!pipeline || op >= pipeline->nops)
		return NULL;

	return &pipeline->ops[op];
}

int smol2d_pipeline_run(void *backend_cntx, struct smol2d_pipeline *pipeline)
{
	struct sdl_backend *be = backend_cntx;
	unsigned int i;

	if (!be || !pipeline)
		return -1;

	for (i = 0; i < pipeline->nops; i++) {
		const struct smol2d_op *op = &pipeline->ops[i];
		struct pipeline_op *ready = &pipeline->ready[i];
		uint32_t pixel;

		if (ready_op(ready, op))
			return -1;

		switch (op->type) {
		case SMOL2D_OP_FILL:
			if (!op->fill.rect.w || !op->fill.rect.h)
				continue;

			pixel = smol2d_colour_pixel(be->cs, &op->fill.colour);

			if (ready->bpp == 1)
				smol2d_c8_fill_masked(ready->pixels, ready->w,
						      ready->h, ready->stride,
						      op->fill.rect.x, op->fill.rect.y,
						      op->fill.rect.w, op->fill.rect.h,
						      (uint8_t)pixel, op->mask);
			else
				smol2d_px_fill_masked(ready->pixels, ready->w,
						      ready->h, ready->stride,
						      ready->bpp,
						      op->fill.rect.x, op->fill.rect.y,
						      op->fill.rect.w, op->fill.rect.h,
						      pixel, op->mask);

			show_call(be->show, ready->surface,
				  op->mask ? SHOW_MASK : SHOW_FILL,
				  op->fill.rect.x, op->fill.rect.y,
				  op->fill.rect.w, op->fill.rect.h);
			break;

		case SMOL2D_OP_BLIT:
			if (ready->bpp == 1)
				smol2d_c8_blit_masked(ready->pixels, ready->w,
						      ready->h, ready->stride,
						      ready->src, ready->srcstride,
						      (unsigned int)ready->from.x,
						      (unsigned int)ready->from.y,
						      ready->from.w, ready->from.h,
						      op->blit.x, op->blit.y,
						      texkey(ready->srctex),
						      op->blit.flip, op->rop, op->mask);
			else
				smol2d_px_blit_masked(ready->pixels, ready->w,
						      ready->h, ready->stride,
						      ready->src, ready->srcstride,
						      (unsigned int)ready->from.x,
						      (unsigned int)ready->from.y,
						      ready->from.w, ready->from.h,
						      ready->bpp, op->blit.x, op->blit.y,
						      texkey(ready->srctex),
						      op->blit.flip, op->rop, op->mask);

			show_call(be->show, ready->surface,
				  op->mask ? SHOW_MASK : SHOW_BLIT,
				  op->blit.x, op->blit.y, ready->from.w, ready->from.h);
			break;
		}
	}

	return 0;
}

void smol2d_pipeline_destroy(void *backend_cntx, struct smol2d_pipeline *pipeline)
{
	(void)backend_cntx;

	if (!pipeline)
		return;

	SDL_free(pipeline->ready);
	SDL_free(pipeline->ops);
	SDL_free(pipeline);
}

static void pumpevents(struct sdl_backend *be)
{
	drainevents(be);
}

/* What show calls to stay alive while it is holding a frame still */
static bool showpump(void *cntx)
{
	struct sdl_backend *be = cntx;

	drainevents(be);

	return be->closing;
}

int smol2d_waitkey(void *backend_cntx, unsigned int timeout)
{
	struct sdl_backend *be = backend_cntx;
	SDL_Event event;
	bool key;

	if (!be)
		return -1;

	key = drainevents(be);

	if (key || !timeout)
		return key;

	while (SDL_WaitEventTimeout(&event, (Sint32)timeout)) {
		if (takeevent(be, &event))
			return 1;

		if (be->closing)
			break;
	}

	return 0;
}

int smol2d_getkey(void *backend_cntx, enum smol2d_key *key, int *down)
{
	struct sdl_backend *be = backend_cntx;

	if (!be || !key || !down)
		return -1;

	drainevents(be);

	if (be->tail == be->head)
		return 0;

	*key = be->keys[be->tail].key;
	*down = be->keys[be->tail].down;
	be->tail = (be->tail + 1) % SDL_arraysize(be->keys);

	return 1;
}

uint64_t smol2d_getticks(void *backend_cntx)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return 0;

	/*
	 * Watching a frame get built takes far longer than the frame is meant
	 * to last, so while show is stepping the clock counts frames instead of
	 * time and the app draws what it would have drawn at speed.
	 */
	if (be->show && be->period)
		return show_ticks(be->show, be->period);

	return (SDL_GetTicksNS() - be->start) / SDL_NS_PER_MS;
}

int smol2d_setframerate(void *backend_cntx, unsigned int fps)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return -1;

	be->period = fps ? SDL_NS_PER_SECOND / fps : 0;
	be->nextframe = SDL_GetTicksNS() + be->period;

	return 0;
}

static void pace(struct sdl_backend *be)
{
	Uint64 now;

	if (!be->period)
		return;

	now = SDL_GetTicksNS();
	if (now < be->nextframe)
		SDL_DelayNS(be->nextframe - now);

	be->nextframe += be->period;

	now = SDL_GetTicksNS();
	if (now > be->nextframe)
		be->nextframe = now + be->period;
}

int smol2d_present(void *backend_cntx)
{
	struct sdl_backend *be = backend_cntx;
	SDL_Surface *backbuffer, *window_fb;
	bool blitted;

	if (!be)
		return -1;

	backbuffer = be->backbuffer.surface;

	window_fb = SDL_GetWindowSurface(be->window);
	if (!window_fb)
		return fail();

	if (window_fb->w == backbuffer->w && window_fb->h == backbuffer->h)
		blitted = SDL_BlitSurface(backbuffer, NULL, window_fb, NULL);
	else
		blitted = SDL_BlitSurfaceScaled(backbuffer, NULL, window_fb, NULL, SDL_SCALEMODE_NEAREST);

	if (!blitted)
		return fail();

	if (!SDL_UpdateWindowSurface(be->window))
		return fail();

	show_present(be->show);

	pumpevents(be);
	pace(be);

	return be->closing ? 1 : 0;
}

int smol2d_getevent(void *backend_cntx, struct smol2d_event *event)
{
	struct sdl_backend *be = backend_cntx;

	if (!be || !event)
		return -1;
	be->events_used = true;
	if (be->etail == be->ehead)
		drainevents(be);
	if (be->etail == be->ehead)
		return 0;
	*event = be->events[be->etail];
	be->etail = (be->etail + 1) % SDL_arraysize(be->events);
	return 1;
}

int smol2d_poll(void *backend_cntx, unsigned int timeout_ms)
{
	struct sdl_backend *be = backend_cntx;
	SDL_Event event;

	if (!be)
		return -1;
	be->events_used = true;
	drainevents(be);
	if (be->etail == be->ehead && timeout_ms && SDL_WaitEventTimeout(&event, (Sint32)timeout_ms))
		takeevent(be, &event);
	return be->etail != be->ehead;
}

/* The window follows: the backbuffer is made again at the new size */
int smol2d_resize(void *backend_cntx, unsigned int w, unsigned int h)
{
	struct sdl_backend *be = backend_cntx;
	struct sdl_tex t = { 0 };

	if (!be || !w || !h)
		return -1;
	if (w == be->backbuffer.tex.w && h == be->backbuffer.tex.h)
		return 0;
	if (textureinit(be, &t, NULL, w, h))
		return -1;
	if (be->palette && !SDL_SetSurfacePalette(t.surface, be->palette)) {
		SDL_DestroySurface(t.surface);
		return fail();
	}
	SDL_DestroySurface(be->backbuffer.surface);
	be->backbuffer.surface = t.surface;
	be->backbuffer.tex = t.tex;
	if (be->show) {
		show_close(be->show);
		be->show = show_open(be->backbuffer.surface, showpump, be);
	}
	SDL_SetWindowSize(be->window, (int)w, (int)h);
	return 0;
}

int smol2d_pointer(void *backend_cntx, int relative, int hide_cursor)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return -1;
	SDL_SetWindowRelativeMouseMode(be->window, relative != 0);
	if (hide_cursor)
		SDL_HideCursor();
	else
		SDL_ShowCursor();
	return 0;
}

/*
 * SDL resamples for us; it does not know the source's clock drifts from
 * ours, so the queue is kept from growing without end by dropping what is
 * more than a quarter of a second behind.
 */
int smol2d_audio_open(void *backend_cntx, double rate)
{
	struct sdl_backend *be = backend_cntx;
	SDL_AudioSpec spec;

	if (!be || rate <= 0)
		return -1;
	if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
		return fail();
	spec.format = SDL_AUDIO_S16;
	spec.channels = 2;
	spec.freq = (int)(rate + 0.5);
	if (be->audio)
		SDL_DestroyAudioStream(be->audio);
	be->audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, NULL, NULL);
	if (!be->audio)
		return fail();
	be->audio_rate = rate;
	SDL_ResumeAudioStreamDevice(be->audio);
	return 0;
}

int smol2d_audio_write(void *backend_cntx, const int16_t *lr, size_t frames)
{
	struct sdl_backend *be = backend_cntx;

	if (!be || !be->audio)
		return -1;
	if (SDL_GetAudioStreamQueued(be->audio) > (int)(be->audio_rate * 4 / 4))
		SDL_ClearAudioStream(be->audio);
	SDL_PutAudioStreamData(be->audio, lr, (int)(frames * 4));
	return 0;
}

void smol2d_audio_gap(void *backend_cntx)
{
	(void)backend_cntx;
}

int smol2d_audio_stats(void *backend_cntx, double *fill_ms)
{
	struct sdl_backend *be = backend_cntx;

	if (!be || !be->audio)
		return -1;
	if (fill_ms)
		*fill_ms = SDL_GetAudioStreamQueued(be->audio) / 4 * 1000.0 / be->audio_rate;
	return 0;
}

/* A window is never a handed-over ring */
int smol2d_park(void *backend_cntx)
{
	return backend_cntx ? 0 : -1;
}

void smol2d_close(void *backend_cntx)
{
	struct sdl_backend *be = backend_cntx;

	if (!be)
		return;
	if (be->audio)
		SDL_DestroyAudioStream(be->audio);

	show_close(be->show);
	SDL_DestroySurface(be->backbuffer.surface);
	SDL_DestroyWindow(be->window);
	SDL_free(be);
	SDL_Quit();
}
