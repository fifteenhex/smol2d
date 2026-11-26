#ifndef NOLIBC
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif

#include <smoldrm.h>
#include <smolinput.h>

#include <smol2d.h>

#define NBUFFERS	2

/*
 * What has changed since a buffer was last put on screen. Each buffer keeps
 * its own list: the one about to be shown was last seen NBUFFERS frames ago,
 * so it needs everything drawn since then, not just this frame's worth.
 *
 * The list is capped at what the kernel will take as damage in one go. When it
 * fills up neighbouring rectangles are merged rather than the whole thing
 * being given up on, so it stays bounded without falling back to the screen.
 */
#define MAXDAMAGE	DRM_MODE_FB_DIRTY_MAX_CLIPS

struct damage {
	struct smol2d_rect rects[MAXDAMAGE];
	unsigned int n;
	unsigned long area;
	bool all;
};

struct drm_tex {
	struct smol2d_tex tex;
	uint8_t *pixels;
	int key;
	bool builtin;
};

struct drm_backend {
	int card;
	uint32_t conn_id;
	uint32_t crtc_id;
	struct drm_mode_modeinfo mode;
	struct smoldrm_dumbbuffer buffers[NBUFFERS];
	struct damage damage[NBUFFERS];
	unsigned int back;
	bool canflip;
	bool nodirty;
	/* a flip has been asked for and its completion event not yet read */
	bool flipping;
	/*
	 * No C8 scanout on this card, so the indexed surface is expanded
	 * through `palette` on the way to a 32bpp buffer instead. See
	 * SMOL2D_CS_C8_EMULATED.
	 */
	bool emulated;
	uint32_t palette[256];
	/*
	 * Emulated, but the host expands: see SMOL2D_CS_C8_PACKED. `scale` is
	 * how much it blows the backbuffer up by, `packed_len` how much of the
	 * buffer the last frame took.
	 */
	bool packed;
	unsigned int scale;
	size_t packed_len;
	struct drm_tex backbuffer;
	struct smol2d_rect clip;
	bool hasclip;
	const struct smol2d_mask *mask;
	uint64_t start;
	uint64_t period;
	uint64_t nextframe;

	struct smolinput_keyboard keyboard;
	bool haskeyboard;
	bool grabbed;
};

/*
 * SMOL2D_MODE=<w>x<h>[@<hz>] picks a mode the connector offers instead of
 * the preferred one, which on a big monitor is far more pixels than a slow
 * machine can push: a 1920x1080 C8 frame is 2 MB, a 640x480 one 300 KB, and
 * the monitor does the scaling for nothing. Without a refresh rate the
 * highest one at that size wins. No match keeps the preferred mode.
 */
static void pickmode(struct drm_mode_get_connector *conn, struct drm_mode_modeinfo *mode)
{
	const char *want = getenv("SMOL2D_MODE");
	unsigned int w = 0, h = 0, hz = 0, i;
	struct drm_mode_modeinfo *m;
	int found = 0;

	if (!want || !want[0])
		return;
	if (sscanf(want, "%ux%u@%u", &w, &h, &hz) < 2)
		return;

	smoldrm_foreach_conn_mode(i, conn, m) {
		if (m->hdisplay != w || m->vdisplay != h)
			continue;
		if (hz && m->vrefresh != hz)
			continue;
		if (!found || m->vrefresh > mode->vrefresh)
			*mode = *m;
		found = 1;
	}
}

static int findoutput(int card, struct drm_mode_card_res *res,
		      uint32_t *conn_id, uint32_t *crtc_id,
		      struct drm_mode_modeinfo *mode)
{
	uint32_t id, encoder_id;
	unsigned int i, j;
	int ret;

	smoldrm_foreach_res_conn(i, res, id) {
		struct drm_mode_get_connector __smoldrm_cleanup_connector conn = { 0 };

		if (smoldrm_getconnector(card, id, &conn))
			continue;

		if (!smoldrm_connectorisusable(&conn))
			continue;

		/* First mode is the preferred one, unless SMOL2D_MODE asks */
		memcpy(mode, SMOLDRM_CAST_FROM_DRM_PTR(conn.modes_ptr), sizeof(*mode));
		pickmode(&conn, mode);

		smoldrm_foreach_conn_enc(j, &conn, encoder_id) {
			ret = smoldrm_getcrtcforencoder(card, res, encoder_id, crtc_id);
			if (ret > 0) {
				*conn_id = id;
				return 0;
			}
		}
	}

	return -ENODEV;
}

#define NSPERSEC	1000000000ull
#define NSPERMS		1000000ull

static uint64_t now_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;

	return (uint64_t)ts.tv_sec * NSPERSEC + (uint64_t)ts.tv_nsec;
}

static void merge(struct smol2d_rect *into, const struct smol2d_rect *with)
{
	int x = into->x < with->x ? into->x : with->x;
	int y = into->y < with->y ? into->y : with->y;
	int right = into->x + (int)into->w;
	int bottom = into->y + (int)into->h;

	if (with->x + (int)with->w > right)
		right = with->x + (int)with->w;
	if (with->y + (int)with->h > bottom)
		bottom = with->y + (int)with->h;

	into->x = x;
	into->y = y;
	into->w = (unsigned int)(right - x);
	into->h = (unsigned int)(bottom - y);
}

/*
 * Fold the list down to at most want entries by merging runs of neighbours.
 * Drawing tends to arrive in some sort of order, so neighbours in the list are
 * usually neighbours on screen and the boxes stay tight. When it does not, the
 * boxes swell to cover the gaps, which is what the running total is for.
 */
static void coalesce(struct damage *d, unsigned int want)
{
	unsigned int run, at, i;

	if (d->n <= want)
		return;

	run = (d->n + want - 1) / want;

	for (at = 0, i = 0; i < d->n; at++) {
		unsigned int end = i + run < d->n ? i + run : d->n;

		d->rects[at] = d->rects[i];
		for (i++; i < end; i++)
			merge(&d->rects[at], &d->rects[i]);
	}

	d->n = at;
	d->area = 0;
	for (i = 0; i < d->n; i++)
		d->area += (unsigned long)d->rects[i].w * d->rects[i].h;
}

/* Every buffer has to be told: they all have to catch up eventually */
static void damaged(struct drm_backend *be, const struct smol2d_tex *tex,
		    int x, int y, unsigned int w, unsigned int h)
{
	struct smol2d_rect rect;
	unsigned int i;

	if (tex != &be->backbuffer.tex)
		return;

	/* the same clipping the fills do, so this is what really got painted */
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

	if (!w || !h ||
	    (unsigned int)x >= be->backbuffer.tex.w || (unsigned int)y >= be->backbuffer.tex.h)
		return;

	if (w > be->backbuffer.tex.w - (unsigned int)x)
		w = be->backbuffer.tex.w - (unsigned int)x;
	if (h > be->backbuffer.tex.h - (unsigned int)y)
		h = be->backbuffer.tex.h - (unsigned int)y;

	rect.x = x;
	rect.y = y;
	rect.w = w;
	rect.h = h;

	for (i = 0; i < NBUFFERS; i++) {
		struct damage *d = &be->damage[i];

		if (d->all)
			continue;

		if (d->n == MAXDAMAGE)
			coalesce(d, MAXDAMAGE / 2);

		d->rects[d->n++] = rect;
		d->area += (unsigned long)w * h;

		/*
		 * Once the pieces add up to the screen there is nothing left to
		 * save, and scattered drawing merges into boxes that cover more
		 * than they hold, so stop counting and take the whole thing.
		 */
		if (d->area >= (unsigned long)be->backbuffer.tex.w * be->backbuffer.tex.h) {
			d->all = true;
			d->n = 0;
			d->area = 0;
		}
	}
}

/*
 * THE SEAT
 *
 * smolutils gives a logged in session a "seat": a directory of the device
 * nodes that session may use, owned by whoever logged in. The nodes under /dev
 * belong to root, so for anybody who is not root the seat is the only way to a
 * card or a keyboard -- and not being root is the normal case for something a
 * person sat down and started. Without it, opening /dev/dri/card0 as a user
 * gets EACCES and there is no display at all.
 *
 * SMOL_SEAT names the directory, and the nodes in it keep the names they have
 * in /dev. None of this is required: with no seat the old paths are used,
 * which is what a bare-metal or single-user setup wants.
 */
#define SMOL2D_SEAT_ENV		"SMOL_SEAT"
#define SMOL2D_SEAT_PATH_MAX	128

/* A node on the seat, if there is a seat and this is on it and we may use it */
static const char *seatnode(char *buf, size_t len, const char *name)
{
	const char *seat = getenv(SMOL2D_SEAT_ENV);
	int n;

	/* set but empty is how a shell says "I did not mean anything by it" */
	if (!seat || !seat[0])
		return NULL;

	n = snprintf(buf, len, "%s/%s", seat, name);
	if (n < 0 || (size_t) n >= len)
		return NULL;

	if (access(buf, R_OK | W_OK))
		return NULL;

	return buf;
}

/*
 * Which card to draw on: what SMOL2D_DRM_CARD says, else this session's seat,
 * else nothing -- and nothing means smoldrm falls back to its own default,
 * which is right for a machine with no seats.
 */
static const char *findcard(char *buf, size_t len)
{
	const char *path = getenv("SMOL2D_DRM_CARD");
	unsigned int i;

	if (path && path[0])
		return path;

	/* Cards are numbered from zero and a seat rarely holds more than one */
	for (i = 0; i < 4; i++) {
		char name[16];

		snprintf(name, sizeof(name), "card%u", i);
		if (seatnode(buf, len, name))
			return buf;
	}

	return NULL;
}

/*
 * The best keyboard on the seat. smolinput does this walk itself, but it does
 * it over /dev/input, which a seated session cannot open -- so do the walk over
 * the seat instead and hand smolinput the winner. The judging is still
 * smolinput's; only the directory is ours, which is what keeps a seat whose
 * first event device is a lid switch off the one with letters on it.
 */
static const char *seatkeyboard(char *buf, size_t len)
{
	char path[SMOL2D_SEAT_PATH_MAX];
	int best = -1;
	unsigned int i;

	for (i = 0; i < SMOLINPUT_MAXDEVICES; i++) {
		char name[16];
		int fd, score;

		snprintf(name, sizeof(name), "event%u", i);
		if (!seatnode(path, sizeof(path), name))
			continue;

		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;

		score = smolinput_scorefd(fd, smolinput_score, NULL);
		close(fd);

		/* scorefd says "not a keyboard" with a negative number */
		if (score > best) {
			best = score;
			snprintf(buf, len, "%s", path);
		}
	}

	return best >= 0 ? buf : NULL;
}

/*
 * A keyboard, if this machine has one. SMOL2D_KEYBOARD names the device to
 * take; failing that the seat's best, and failing that smolinput scores every
 * /dev/input/event* and picks the winner.
 *
 * Not finding one is not a failure. Plenty of what draws here has nothing to
 * type on, and getkey() answers "nothing happened" all day without a keyboard,
 * so a demo that only watches the clock still runs.
 */
static void openkeyboard(struct drm_backend *be)
{
	char seat[SMOL2D_SEAT_PATH_MAX];
	const char *path = getenv("SMOL2D_KEYBOARD");

	/* set but empty is how a shell says "I did not mean anything by it" */
	if (path && !path[0])
		path = NULL;

	if (!path)
		path = seatkeyboard(seat, sizeof(seat));

	be->haskeyboard = smolinput_open(&be->keyboard, path) == 0;
}

int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs)
{
	struct drm_mode_card_res __smoldrm_cleanup_resources res = { 0 };
	char cardpath[SMOL2D_SEAT_PATH_MAX];
	struct drm_backend *be;
	unsigned int i, c8;
	int card;

	if (!backend_cntx)
		return -1;

	if (cs != SMOL2D_CS_C8 && cs != SMOL2D_CS_C8_EMULATED &&
	    cs != SMOL2D_CS_C8_PACKED)
		return -1;

	/*
	 * SMOL2D_C8=emulated|packed: what a plain C8 request becomes. For a
	 * program that asks for C8 and knows nothing else, on a display that
	 * has no C8 (simpledrm has none) or behind a host that expands the
	 * packed frame itself -- chosen by whoever starts the program, since
	 * only they know what is at the other end.
	 */
	if (cs == SMOL2D_CS_C8) {
		const char *want = getenv("SMOL2D_C8");

		if (want && !strcmp(want, "emulated"))
			cs = SMOL2D_CS_C8_EMULATED;
		else if (want && !strcmp(want, "packed"))
			cs = SMOL2D_CS_C8_PACKED;
	}

	card = smoldrm_open(findcard(cardpath, sizeof(cardpath)));
	if (card < 0)
		return -1;

	be = calloc(1, sizeof(*be));
	if (!be)
		goto err_close;

	be->card = card;
	be->start = now_ns();
	be->packed = (cs == SMOL2D_CS_C8_PACKED);
	be->emulated = (cs == SMOL2D_CS_C8_EMULATED) || be->packed;
	be->scale = 1;

	/*
	 * Until the first smol2d_setpalette() an emulated screen would expand
	 * to all black and look broken rather than empty, so start on a grey
	 * ramp -- which is also what a CLUT nobody has written looks like.
	 */
	if (be->emulated) {
		unsigned int c;

		for (c = 0; c < 256; c++)
			be->palette[c] = ((uint32_t)c << 16) | ((uint32_t)c << 8) | c;
	}

	if (smoldrm_getresources(card, &res))
		goto err_free;

	if (findoutput(card, &res, &be->conn_id, &be->crtc_id, &be->mode))
		goto err_free;

	for (i = 0; i < NBUFFERS; i++) {
		int ret = be->emulated
			? smoldrm_dumbbuffer_simple(card, &be->mode, &be->buffers[i])
			: smoldrm_dumbbuffer_c8(card, &be->mode, &be->buffers[i]);

		/*
		 * No C8 framebuffer on this display (the kernel refuses the
		 * format): emulate it rather than fail, which is what a
		 * program asking for C8 would have to do by hand otherwise.
		 */
		if (ret && !be->emulated && !i) {
			be->emulated = true;
			for (c8 = 0; c8 < 256; c8++)
				be->palette[c8] = ((uint32_t)c8 << 16) |
						  ((uint32_t)c8 << 8) | c8;
			/*
			 * The C8 buffer may have been made before the kernel
			 * refused its framebuffer: give it back. On a display
			 * whose memory is a small fixed pool (sonnet-display's
			 * heads) it would otherwise keep the room the two
			 * real buffers need.
			 */
			if (be->buffers[0].dmcb.handle)
				smoldrm_cleanupdumbbuffer(&be->buffers[0]);
			memset(&be->buffers[0], 0, sizeof(be->buffers[0]));
			i--;		/* wraps; the loop brings it back to 0 */
			continue;
		}
		if (ret)
			goto err_buffers;
	}

	if (smoldrm_attachdumbbuffertocrtc(&be->buffers[0], be->conn_id, be->crtc_id, &be->mode))
		goto err_buffers;

	be->back = 1;

	if (be->packed && be->mode.hdisplay >= 640 && be->mode.vdisplay >= 400)
		be->scale = 2;

	be->backbuffer.tex.w = be->mode.hdisplay / be->scale;
	be->backbuffer.tex.h = be->mode.vdisplay / be->scale;
	be->backbuffer.key = -1;
	be->backbuffer.builtin = true;
	be->backbuffer.pixels = calloc((size_t)be->backbuffer.tex.w, be->backbuffer.tex.h);
	if (!be->backbuffer.pixels)
		goto err_buffers;

	/* none of the buffers has anything of ours in it yet */
	damaged(be, &be->backbuffer.tex, 0, 0, be->backbuffer.tex.w, be->backbuffer.tex.h);

	openkeyboard(be);

	*backend_cntx = be;
	return 0;

err_buffers:
	while (i--)
		smoldrm_cleanupdumbbuffer(&be->buffers[i]);
err_free:
	free(be);
err_close:
	smoldrm_close(card);
	return -1;
}

int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette)
{
	struct drm_backend *be = backend_cntx;
	struct smoldrm_clut clut;
	unsigned int i;

	if (!be || !palette)
		return -1;

	/*
	 * A real CLUT is the scanout's business and costs nothing to change.
	 * An emulated one is baked into the pixels already on screen, so every
	 * buffer has to be expanded again -- which is why a game that flashes
	 * the palette is the expensive case here and free on real C8.
	 */
	if (be->emulated) {
		smol2d_c8_clut(be->palette, palette);

		for (i = 0; i < NBUFFERS; i++)
			be->damage[i].all = true;

		return 0;
	}

	for (i = 0; i < SMOLDRM_CLUT_SIZE; i++) {
		const struct smol2d_colour_chunky *c = &palette->colours[i];

		smoldrm_clut_setentry(&clut, (uint8_t)i, c->r, c->g, c->b);
	}

	return smoldrm_setclut(be->card, be->crtc_id, &clut) ? -1 : 0;
}

int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	(void)backend_cntx;
	(void)w;
	(void)h;
	return -1;
}

struct smol2d_tex *smol2d_getbackbuffer(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;

	if (!be)
		return NULL;

	return &be->backbuffer.tex;
}

int smol2d_tex_create(void *backend_cntx, struct smol2d_tex **tex,
		      unsigned int width, unsigned int height)
{
	struct drm_tex *drmtex;

	if (!backend_cntx || !tex || !width || !height)
		return -1;

	drmtex = calloc(1, sizeof(*drmtex));
	if (!drmtex)
		return -1;

	drmtex->pixels = calloc((size_t)width, height);
	if (!drmtex->pixels) {
		free(drmtex);
		return -1;
	}

	drmtex->tex.w = width;
	drmtex->tex.h = height;
	drmtex->key = -1;

	*tex = &drmtex->tex;
	return 0;
}

void smol2d_tex_destroy(void *backend_cntx, struct smol2d_tex *tex)
{
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	(void)backend_cntx;

	if (!drmtex || drmtex->builtin)
		return;

	free(drmtex->pixels);
	free(drmtex);
}

int smol2d_tex_load(void *backend_cntx, struct smol2d_tex *tex, const uint8_t *pixels)
{
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	if (!drmtex || !pixels)
		return -1;

	memcpy(drmtex->pixels, pixels, (size_t)drmtex->tex.w * drmtex->tex.h);

	/*
	 * Loading the backbuffer is drawing all of it.  Without this a program
	 * that hands over whole frames (Quake's VID_Update) got nothing copied
	 * to the display at present, except when something else marked the
	 * buffers dirty -- a palette change -- so the screen moved in jumps,
	 * at palette flashes.
	 */
	damaged(backend_cntx, tex, 0, 0, drmtex->tex.w, drmtex->tex.h);

	return 0;
}

uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride)
{
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	(void)backend_cntx;

	if (!drmtex || !stride)
		return NULL;

	*stride = drmtex->tex.w;
	return drmtex->pixels;
}

int smol2d_tex_touch(void *backend_cntx, struct smol2d_tex *tex,
		     const struct smol2d_rect *rect)
{
	struct drm_backend *be = backend_cntx;

	if (!be || !tex || !rect)
		return -1;

	damaged(be, tex, rect->x, rect->y, rect->w, rect->h);
	return 0;
}

int smol2d_setclip(void *backend_cntx, const struct smol2d_rect *clip)
{
	struct drm_backend *be = backend_cntx;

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

	m = calloc(1, sizeof(*m));
	if (!m)
		return -1;

	stride = (width + 7) / 8;

	m->bits = calloc(stride, height);
	if (!m->bits) {
		free(m);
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

	free(mask->bits);
	free(mask);
}

int smol2d_setmask(void *backend_cntx, const struct smol2d_mask *mask)
{
	struct drm_backend *be = backend_cntx;

	if (!be)
		return -1;

	be->mask = mask;

	return 0;
}

int smol2d_tex_clear(void *backend_cntx, struct smol2d_tex *tex, const struct smol2d_colour *colour)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	if (!be || !drmtex || !colour)
		return -1;

	if (!be->hasclip && !be->mask) {
		memset(drmtex->pixels, colour->indexed.index,
		       (size_t)drmtex->tex.w * drmtex->tex.h);
		damaged(be, tex, 0, 0, drmtex->tex.w, drmtex->tex.h);
		return 0;
	}

	if (!be->hasclip) {
		smol2d_c8_fill_masked(drmtex->pixels, drmtex->tex.w, drmtex->tex.h,
				      drmtex->tex.w, 0, 0, drmtex->tex.w, drmtex->tex.h,
				      colour->indexed.index, be->mask);
		damaged(be, tex, 0, 0, drmtex->tex.w, drmtex->tex.h);
		return 0;
	}

	smol2d_c8_fill_masked(drmtex->pixels, drmtex->tex.w, drmtex->tex.h,
			      drmtex->tex.w, be->clip.x, be->clip.y,
			      be->clip.w, be->clip.h,
			      colour->indexed.index, be->mask);
	damaged(be, tex, be->clip.x, be->clip.y, be->clip.w, be->clip.h);

	return 0;
}

int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key)
{
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	(void)backend_cntx;

	if (!drmtex || key > 255)
		return -1;

	drmtex->key = key < 0 ? -1 : key;

	return 0;
}

int smol2d_tex_renderto(void *backend_cntx, struct smol2d_tex *tex, struct smol2d_drawlist *drawlist)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;
	unsigned int i;

	if (!be || !drmtex || !drawlist)
		return -1;

	for (i = 0; i < drawlist->nsprites; i++) {
		const struct smol2d_sprite *sprite = drawlist->sprites[i];
		const struct drm_tex *from;

		if (!sprite || !sprite->tex)
			continue;

		from = (const struct drm_tex *)sprite->tex;
		smol2d_c8_blit(drmtex->pixels, drmtex->tex.w, drmtex->tex.h,
			       from->pixels, from->tex.w, from->tex.h,
			       sprite->x, sprite->y, from->key);
		damaged(be, tex, sprite->x, sprite->y, from->tex.w, from->tex.h);
	}

	return 0;
}

/* the few a game names, out of the hundreds an input device can send */
static enum smol2d_key whichkey(uint16_t code)
{
	switch (code) {
	case KEY_SPACE:
		return SMOL2D_KEY_SPACE;
	case KEY_UP:
		return SMOL2D_KEY_UP;
	case KEY_DOWN:
		return SMOL2D_KEY_DOWN;
	case KEY_LEFT:
		return SMOL2D_KEY_LEFT;
	case KEY_RIGHT:
		return SMOL2D_KEY_RIGHT;
	case KEY_ENTER:
	case KEY_KPENTER:
		return SMOL2D_KEY_ENTER;
	case KEY_ESC:
		return SMOL2D_KEY_ESC;
	case KEY_LEFTCTRL:
	case KEY_RIGHTCTRL:
		return SMOL2D_KEY_CTRL;
	case KEY_LEFTSHIFT:
	case KEY_RIGHTSHIFT:
		return SMOL2D_KEY_SHIFT;
	case KEY_LEFTALT:
	case KEY_RIGHTALT:
		return SMOL2D_KEY_ALT;
	case KEY_TAB:
		return SMOL2D_KEY_TAB;
	case KEY_Y:
		return SMOL2D_KEY_Y;
	case KEY_N:
		return SMOL2D_KEY_N;
	/* KEY_1..KEY_9 then KEY_0, in a row */
	case KEY_1 ... KEY_9:
		return (enum smol2d_key)(SMOL2D_KEY_1 + (code - KEY_1));
	case KEY_0:
		return SMOL2D_KEY_0;
	case KEY_COMMA:
		return SMOL2D_KEY_COMMA;
	case KEY_DOT:
		return SMOL2D_KEY_PERIOD;
	case KEY_MINUS:
	case KEY_KPMINUS:
		return SMOL2D_KEY_MINUS;
	case KEY_EQUAL:
	case KEY_KPPLUS:
		return SMOL2D_KEY_EQUALS;
	default:
		return SMOL2D_KEY_OTHER;
	}
}

int smol2d_getkey(void *backend_cntx, enum smol2d_key *key, int *down)
{
	struct drm_backend *be = backend_cntx;
	struct smolinput_key got;
	int ret;

	if (!be || !key || !down)
		return -1;

	if (!be->haskeyboard)
		return 0;

	ret = smolinput_readkey(&be->keyboard, &got);
	if (ret <= 0)
		return ret;

	/* a key that repeats has not been let go, so it is still down */
	*key = whichkey(got.code);
	*down = got.state != SMOLINPUT_RELEASED;

	return 1;
}

int smol2d_waitkey(void *backend_cntx, unsigned int timeout)
{
	struct drm_backend *be = backend_cntx;
	struct smolinput_key got;
	int ret;

	if (!be)
		return -1;

	if (!be->haskeyboard)
		return 0;

	ret = smolinput_waitkey(&be->keyboard, &got, timeout ? (int)timeout : 0);
	if (ret <= 0)
		return ret;

	/* only a press counts, or letting go of the key that got here counts */
	return got.state == SMOLINPUT_PRESSED;
}

uint64_t smol2d_getticks(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;

	if (!be)
		return 0;

	return (now_ns() - be->start) / NSPERMS;
}

int smol2d_setframerate(void *backend_cntx, unsigned int fps)
{
	struct drm_backend *be = backend_cntx;

	if (!be)
		return -1;

	be->period = fps ? NSPERSEC / fps : 0;
	be->nextframe = now_ns() + be->period;

	return 0;
}

static void pace(struct drm_backend *be)
{
	uint64_t now = now_ns();

	if (!be->period)
		return;

	if (now < be->nextframe) {
		struct timespec left = {
			.tv_sec = (time_t)((be->nextframe - now) / NSPERSEC),
			.tv_nsec = (long)((be->nextframe - now) % NSPERSEC),
		};

		nanosleep(&left, NULL);
	}

	be->nextframe += be->period;

	now = now_ns();
	if (now > be->nextframe)
		be->nextframe = now + be->period;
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

/*
 * A made ready pipeline. The op list is copied in and what the backend can
 * settle in advance is settled here: where each target's pixels are and how
 * big it is. Running it does none of that again, so a frame costs the dynamic
 * fields the caller wrote and the paint itself.
 */
struct pipeline_op {
	uint8_t *pixels;
	unsigned int w, h;

	/* blits: where the source is and which part of it is wanted */
	const struct drm_tex *srctex;
	const uint8_t *src;
	unsigned int srcstride;
	struct smol2d_rect from;
};

struct smol2d_pipeline {
	struct smol2d_op *ops;
	struct pipeline_op *ready;
	unsigned int nops;
};

int smol2d_pipeline_create(void *backend_cntx, const struct smol2d_op *ops,
			   unsigned int nops, struct smol2d_pipeline **pipeline)
{
	struct smol2d_pipeline *p;
	unsigned int i;

	if (!backend_cntx || !pipeline || (!ops && nops))
		return -1;

	p = calloc(1, sizeof(*p));
	if (!p)
		return -1;

	p->ops = calloc(nops ? nops : 1, sizeof(*p->ops));
	p->ready = calloc(nops ? nops : 1, sizeof(*p->ready));
	if (!p->ops || !p->ready) {
		smol2d_pipeline_destroy(backend_cntx, p);
		return -1;
	}

	if (nops)
		memcpy(p->ops, ops, nops * sizeof(*ops));
	p->nops = nops;

	for (i = 0; i < nops; i++) {
		const struct drm_tex *dst = (const struct drm_tex *)ops[i].dst;

		if (!dst)
			goto err;

		p->ready[i].pixels = dst->pixels;
		p->ready[i].w = dst->tex.w;
		p->ready[i].h = dst->tex.h;

		switch (ops[i].type) {
		case SMOL2D_OP_FILL:
			break;
		case SMOL2D_OP_BLIT: {
			const struct drm_tex *src = (const struct drm_tex *)ops[i].blit.src;

			if (!src || resolvefrom(&p->ready[i].from, &ops[i].blit.from,
						src->tex.w, src->tex.h))
				goto err;

			p->ready[i].srctex = src;
			p->ready[i].src = src->pixels;
			p->ready[i].srcstride = src->tex.w;
			break;
		}
		default:
			goto err;
		}
	}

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
	struct drm_backend *be = backend_cntx;
	unsigned int i;

	if (!be || !pipeline)
		return -1;

	for (i = 0; i < pipeline->nops; i++) {
		const struct smol2d_op *op = &pipeline->ops[i];
		const struct pipeline_op *ready = &pipeline->ready[i];

		switch (op->type) {
		case SMOL2D_OP_FILL:
			if (!op->fill.rect.w || !op->fill.rect.h)
				continue;

			smol2d_c8_fill_masked(ready->pixels, ready->w, ready->h, ready->w,
					      op->fill.rect.x, op->fill.rect.y,
					      op->fill.rect.w, op->fill.rect.h,
					      op->fill.colour.indexed.index, op->mask);
			damaged(be, op->dst, op->fill.rect.x, op->fill.rect.y,
				op->fill.rect.w, op->fill.rect.h);
			break;

		case SMOL2D_OP_BLIT:
			smol2d_c8_blit_masked(ready->pixels, ready->w, ready->h, ready->w,
					      ready->src, ready->srcstride,
					      (unsigned int)ready->from.x,
					      (unsigned int)ready->from.y,
					      ready->from.w, ready->from.h,
					      op->blit.x, op->blit.y, ready->srctex->key,
					      op->blit.flip, op->rop, op->mask);
			damaged(be, op->dst, op->blit.x, op->blit.y,
				ready->from.w, ready->from.h);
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

	free(pipeline->ready);
	free(pipeline->ops);
	free(pipeline);
}

/*
 * The packed frame: one rectangle covering everything this buffer is behind
 * on, as indices, with the palette in front. A frame's worth of damage is
 * nearly always one region anyway, and the header is the only place a
 * rectangle can go -- the kernel is only ever told about the rows it took.
 */
static void flush_packed(struct drm_backend *be, struct smoldrm_dumbbuffer *buffer,
			 const struct damage *d)
{
	unsigned int stride = be->backbuffer.tex.w;
	struct smol2d_rect r = { 0, 0, be->backbuffer.tex.w, be->backbuffer.tex.h };
	uint8_t *p = buffer->mapped;
	unsigned int i, row;

	if (!d->all) {
		if (!d->n) {
			be->packed_len = 0;
			return;
		}
		r = d->rects[0];
		for (i = 1; i < d->n; i++)
			merge(&r, &d->rects[i]);
	}

	memcpy(p, SMOL2D_C8P_MAGIC, 4);
	p[4] = (uint8_t)(r.x >> 8);
	p[5] = (uint8_t)r.x;
	p[6] = (uint8_t)(r.y >> 8);
	p[7] = (uint8_t)r.y;
	p[8] = (uint8_t)(r.w >> 8);
	p[9] = (uint8_t)r.w;
	p[10] = (uint8_t)(r.h >> 8);
	p[11] = (uint8_t)r.h;
	p[12] = (uint8_t)be->scale;
	p[13] = p[14] = p[15] = 0;
	p += SMOL2D_C8P_HDR;

	for (i = 0; i < 256; i++, p += 3) {
		p[0] = (uint8_t)(be->palette[i] >> 16);
		p[1] = (uint8_t)(be->palette[i] >> 8);
		p[2] = (uint8_t)be->palette[i];
	}

	for (row = 0; row < r.h; row++, p += r.w)
		memcpy(p, be->backbuffer.pixels +
		       (size_t)(r.y + (int)row) * stride + (unsigned int)r.x, r.w);

	be->packed_len = SMOL2D_C8P_PAYLOAD + (size_t)r.w * r.h;
}

/* Only what changed goes over, which on a slow bus is most of the frame time */
static void flush(struct drm_backend *be, struct smoldrm_dumbbuffer *buffer,
		  const struct damage *d)
{
	unsigned int pitch = SMOLDRM_DUMBBUFFER_PITCH(buffer);
	unsigned int stride = be->backbuffer.tex.w;
	unsigned int i, row;

	if (be->packed) {
		flush_packed(be, buffer, d);
		return;
	}

	if (d->all) {
		if (be->emulated)
			smol2d_c8_expand(buffer->mapped, pitch, be->backbuffer.pixels,
					 stride, be->backbuffer.tex.w,
					 be->backbuffer.tex.h, be->palette);
		else
			smol2d_c8_copy(buffer->mapped, pitch, be->backbuffer.pixels,
				       be->backbuffer.tex.w, be->backbuffer.tex.h);
		return;
	}

	for (i = 0; i < d->n; i++) {
		const struct smol2d_rect *r = &d->rects[i];
		const uint8_t *from = be->backbuffer.pixels +
				      (size_t)r->y * stride + (unsigned int)r->x;
		uint8_t *to;

		/* A pixel is four bytes wide when it is being expanded */
		if (be->emulated) {
			to = (uint8_t *)buffer->mapped +
			     (size_t)r->y * pitch + (size_t)r->x * 4;

			smol2d_c8_expand(to, pitch, from, stride, r->w, r->h,
					 be->palette);
			continue;
		}

		to = (uint8_t *)buffer->mapped +
		     (size_t)r->y * pitch + (unsigned int)r->x;

		if (r->w == 1) {
			for (row = 0; row < r->h; row++, to += pitch, from += stride)
				*to = *from;
			continue;
		}

		for (row = 0; row < r->h; row++, to += pitch, from += stride)
			memcpy(to, from, r->w);
	}
}

/*
 * Hand the kernel the same rectangles. Drivers that keep the screen in their
 * own memory copy only these instead of the lot; the ones that scan out of our
 * buffer directly have no dirty handler at all and the ioctl comes back as
 * ENOSYS, so ask once and take the answer.
 */
static void hint(struct drm_backend *be, uint32_t fbid, const struct damage *d)
{
	struct drm_clip_rect clips[MAXDAMAGE];
	struct drm_mode_fb_dirty_cmd dirty = { 0 };
	unsigned int i;

	if (be->nodirty || (!d->n && !d->all))
		return;

	/*
	 * The rows the packed frame took, whatever rectangle it describes.
	 * Only when the frame is not about to be flipped to: a flip takes the
	 * whole buffer over anyway, and a dirty on a buffer no plane is
	 * showing is a syscall that does nothing.
	 */
	if (be->packed && be->flipping)
		return;
	if (be->packed) {
		unsigned int pitch = SMOLDRM_DUMBBUFFER_PITCH(&be->buffers[0]);
		unsigned int rows = (unsigned int)((be->packed_len + pitch - 1) / pitch);

		if (!rows)
			return;
		clips[0].x1 = 0;
		clips[0].y1 = 0;
		clips[0].x2 = (unsigned short)be->mode.hdisplay;
		clips[0].y2 = (unsigned short)rows;
		dirty.fb_id = fbid;
		dirty.num_clips = 1;
		dirty.clips_ptr = SMOLDRM_CAST_TO_DRM_PTR(clips);
		if (ioctl(be->card, DRM_IOCTL_MODE_DIRTYFB, &dirty))
			be->nodirty = true;
		return;
	}

	if (d->all) {
		clips[0].x1 = 0;
		clips[0].y1 = 0;
		clips[0].x2 = (unsigned short)be->backbuffer.tex.w;
		clips[0].y2 = (unsigned short)be->backbuffer.tex.h;
	}

	for (i = 0; !d->all && i < d->n; i++) {
		const struct smol2d_rect *r = &d->rects[i];

		clips[i].x1 = (unsigned short)r->x;
		clips[i].y1 = (unsigned short)r->y;
		clips[i].x2 = (unsigned short)(r->x + (int)r->w);
		clips[i].y2 = (unsigned short)(r->y + (int)r->h);
	}

	dirty.fb_id = fbid;
	dirty.num_clips = d->all ? 1 : d->n;
	dirty.clips_ptr = SMOLDRM_CAST_TO_DRM_PTR(clips);

	if (ioctl(be->card, DRM_IOCTL_MODE_DIRTYFB, &dirty))
		be->nodirty = true;
}

/*
 * The previous flip's completion event.  Until it has come, the buffer that
 * flip replaced may still be on the display (or, on a display that is a
 * window on another machine, still be read by it), and that is the buffer
 * the next frame goes into: so present waits here BEFORE copying the frame
 * in, not only before the next flip.  The frame itself was drawn in the
 * backbuffer in RAM meanwhile, so the wait overlaps the drawing.
 */
static void flip_wait(struct drm_backend *be)
{
	while (be->flipping) {
		char buf[256];
		ssize_t n = read(be->card, buf, sizeof(buf));
		ssize_t at = 0;

		if (n <= 0) {
			be->flipping = false;
			break;
		}
		while (at + (ssize_t)sizeof(struct drm_event) <= n) {
			const struct drm_event *e = (const struct drm_event *)(buf + at);

			if (e->type == DRM_EVENT_FLIP_COMPLETE)
				be->flipping = false;
			if (e->length < sizeof(*e))
				break;
			at += e->length;
		}
	}
}

/*
 * A flip is already synchronised to the display, so there is no waiting for
 * a vblank first; the only wait is for the previous flip, which the kernel
 * refuses to queue a second behind (EBUSY). It asks for an event and the next
 * flip reads it, so a frame that took longer than a refresh -- every frame,
 * on a slow machine -- does not wait at all.
 */
static int flip(struct drm_backend *be, uint32_t fbid)
{
	struct drm_mode_crtc_page_flip pageflip = {
		.crtc_id = be->crtc_id,
		.fb_id = fbid,
		.flags = DRM_MODE_PAGE_FLIP_EVENT,
	};

	flip_wait(be);
	if (ioctl(be->card, DRM_IOCTL_MODE_PAGE_FLIP, &pageflip))
		return -1;

	be->flipping = true;
	return 0;
}

/*
 * SMOL2D_STAMP=1: a frame counter in the top left corner of every frame
 * that goes to the display, 16 bits as 16 blocks of 8x8 pixels (white =
 * 1, black = 0, most significant first), drawn after the frame.  For
 * measuring what a display really shows, frame by frame (sonnetfw's
 * scanstamp reads it back from the A4000's scan-out at every vblank).
 * 32 bits a pixel only.
 */
static void stamp(struct drm_backend *be, struct smoldrm_dumbbuffer *buffer)
{
	static int on = -1;
	static unsigned int count;
	unsigned int pitch = SMOLDRM_DUMBBUFFER_PITCH(buffer) / 4, x, y, b;
	uint32_t *px = buffer->mapped;

	if (on < 0) {
		const char *e = getenv("SMOL2D_STAMP");

		on = e && *e == '1';
	}
	if (!on || !px || buffer->dmcb.bpp != 32 || be->mode.hdisplay < 128 || be->mode.vdisplay < 8)
		return;
	count++;
	for (b = 0; b < 16; b++) {
		uint32_t v = (count >> (15 - b)) & 1 ? 0x00ffffff : 0;

		for (y = 0; y < 8; y++)
			for (x = 0; x < 8; x++)
				px[y * pitch + b * 8 + x] = v;
	}
}

int smol2d_present(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;
	struct smoldrm_dumbbuffer *buffer;
	struct damage *d;

	if (!be)
		return -1;

	buffer = &be->buffers[be->back];
	d = &be->damage[be->back];

	{
		/*
		 * With SMOL2D_STAMP, where a frame's time goes: drawing (from the
		 * last present to this one), waiting for the last flip, copying.
		 * Every 5 s: means and maxima, and how many frames took over
		 * 60 ms, the ones a 60 Hz display holds for four refreshes.
		 */
		static uint64_t last, t_stat;
		static double sum_draw, sum_wait, sum_copy, max_draw, max_wait, max_copy;
		static unsigned int n, slow, slow_wait;
		uint64_t a = now_ns(), b, c;

		flip_wait(be);
		b = now_ns();
		flush(be, buffer, d);
		stamp(be, buffer);
		c = now_ns();
		if (getenv("SMOL2D_STAMP") && last) {
			double dr = (a - last) / 1e6, w = (b - a) / 1e6, cp = (c - b) / 1e6;

			sum_draw += dr; sum_wait += w; sum_copy += cp;
			if (dr > max_draw) max_draw = dr;
			if (w > max_wait) max_wait = w;
			if (cp > max_copy) max_copy = cp;
			if (c - last > 60000000ull) {
				slow++;
				if (w > dr && w > cp)
					slow_wait++;
			}
			n++;
			if (c - t_stat > 5000000000ull) {
				fprintf(stderr, "smol2d: %u frames: draw %.1f ms (max %.1f), wait for the "
					"flip %.1f (max %.1f), copy %.1f (max %.1f); %u over 60 ms, %u of "
					"them mostly waiting\n", n, sum_draw / n, max_draw, sum_wait / n,
					max_wait, sum_copy / n, max_copy, slow, slow_wait);
				n = slow = slow_wait = 0;
				sum_draw = sum_wait = sum_copy = max_draw = max_wait = max_copy = 0;
				t_stat = c;
			}
		}
		last = c;
	}
	hint(be, buffer->fbid, d);
	d->n = 0;
	d->area = 0;
	d->all = false;

	if (flip(be, buffer->fbid)) {
		if (smoldrm_attachdumbbuffertocrtc(buffer, be->conn_id, be->crtc_id, &be->mode))
			return -1;
	}

	be->back = (be->back + 1) % NBUFFERS;
	pace(be);

	return 0;
}

void smol2d_close(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;
	unsigned int i;

	if (!be)
		return;

	if (be->haskeyboard) {
		if (be->grabbed)
			smolinput_grab(&be->keyboard, 0);

		smolinput_close(&be->keyboard);
	}

	for (i = 0; i < NBUFFERS; i++)
		smoldrm_cleanupdumbbuffer(&be->buffers[i]);

	free(be->backbuffer.pixels);
	smoldrm_close(be->card);
	free(be);
}
