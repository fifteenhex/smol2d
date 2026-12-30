// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * smol2dvnc - smol2d on a VNC socket.
 *
 * The display is smolrfb: every frame present() puts up goes to every
 * viewer connected, the rows that changed and no more, and the viewers'
 * keyboards and mice come back as smol2d events. The drawing is the
 * header's software paths over plain memory - there is no engine to hand
 * anything to - so this is also the backend to read to see what smol2d
 * asks of one.
 *
 * Where a display mode would be, the environment says:
 *
 *	SMOL2D_VNC=<port>		listen there (5900)
 *	SMOL2D_VNC_BIND=<addr>		on that address (127.0.0.1: there
 *					is no authentication in RFB)
 *	SMOL2D_VNC_SIZE=<w>x<h>		the first size (640x480)
 *	SMOL2D_VNC_NAME=<name>		what the viewers' title bars say
 *
 * and smol2d_resize() changes the size while it runs, for every viewer that
 * can follow (DesktopSize); with one connected that cannot, it says no and
 * the program keeps the size it has.
 *
 * Sound is QEMU's audio extension, which gtk-vnc viewers play, through
 * smolrfb_audio's jitter buffer and resampler: the samples come from a
 * machine's clock and leave on ours.
 *
 * A pointer in a viewer that grabbed it (gtk-vnc in relative mode, which
 * smol2d_pointer() asks for) arrives as motion round 0x7FFF; it is handed on
 * as a relative event of the motion alone.
 */
#ifndef NOLIBC
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#endif

#include "smolrfb.h"
#include "smolrfb_audio.h"

#include <smol2d.h>
#include <smol2d_keys.h>

#define DEFAULT_PORT	5900
#define DEFAULT_WIDTH	640
#define DEFAULT_HEIGHT	480
#define QUEUE		256

struct vnc_tex {
	struct smol2d_tex tex;
	uint8_t *px;
	unsigned int stride;
	int key;
	int builtin;
};

struct vnc_backend {
	enum smol2d_colourspace cs;
	unsigned int bpp;
	struct vnc_tex bb;
	uint32_t clut[256];
	struct smol2d_rect clip;
	int hasclip;
	const struct smol2d_mask *mask;

	struct smolrfb rfb;
	uint32_t *fb, *prev;		/* what the viewers see, what they were sent */
	size_t fbcap;
	int have_prev;

	struct smol2d_event q[QUEUE];
	unsigned int qh, qt;
	int shift;

	struct smolrfb_apipe *ap;	/* big: on the heap */

	uint64_t t0, period, next;
};

static uint64_t now_ns(void)
{
	return smolrfb_now_ns();
}

/* ---- input ------------------------------------------------------------- */

static void push(struct vnc_backend *be, const struct smol2d_event *ev)
{
	be->q[be->qh] = *ev;
	be->qh = (be->qh + 1) % QUEUE;
	/* not keeping up: the oldest goes */
	if (be->qh == be->qt)
		be->qt = (be->qt + 1) % QUEUE;
}

static void on_key(void *u, uint32_t keysym, int down)
{
	struct vnc_backend *be = u;
	struct smol2d_event ev = { 0 };

	if (keysym == 0xffe1 || keysym == 0xffe2)
		be->shift = down;
	ev.type = SMOL2D_EV_KEY;
	ev.keysym = keysym;
	ev.code = smol2d_keysym_code(keysym);
	ev.down = down;
	push(be, &ev);
}

static void on_pointer(void *u, int client, int x, int y, unsigned int buttons)
{
	struct vnc_backend *be = u;
	struct smol2d_event ev = { 0 };

	ev.type = SMOL2D_EV_POINTER;
	ev.seat = client;
	ev.buttons = buttons;
	if (smolrfb_client_relative(&be->rfb, client)) {
		ev.relative = 1;
		ev.x = x - 0x7fff;
		ev.y = y - 0x7fff;
	} else {
		ev.x = x;
		ev.y = y;
	}
	push(be, &ev);
}

int smol2d_getevent(void *backend_cntx, struct smol2d_event *event)
{
	struct vnc_backend *be = backend_cntx;

	if (!be || !event)
		return -1;
	if (be->qt == be->qh)
		smolrfb_poll(&be->rfb, 0);
	if (be->qt == be->qh)
		return 0;
	*event = be->q[be->qt];
	be->qt = (be->qt + 1) % QUEUE;
	return 1;
}

static void serve_audio(struct vnc_backend *be)
{
	if (be->ap)
		smolrfb_apipe_serve(be->ap, &be->rfb, now_ns());
}

int smol2d_poll(void *backend_cntx, unsigned int timeout_ms)
{
	struct vnc_backend *be = backend_cntx;

	if (!be)
		return -1;
	serve_audio(be);
	if (be->qt != be->qh)
		timeout_ms = 0;
	if (smolrfb_poll(&be->rfb, (int)timeout_ms) < 0)
		return -1;
	serve_audio(be);
	return be->qt != be->qh;
}

/* the few keys a game names */
static enum smol2d_key whichkey(uint32_t keysym)
{
	switch (keysym) {
	case ' ': return SMOL2D_KEY_SPACE;
	case 0xff52: case 0xff97: return SMOL2D_KEY_UP;
	case 0xff54: case 0xff99: return SMOL2D_KEY_DOWN;
	case 0xff51: case 0xff96: return SMOL2D_KEY_LEFT;
	case 0xff53: case 0xff98: return SMOL2D_KEY_RIGHT;
	case 0xff0d: case 0xff8d: return SMOL2D_KEY_ENTER;
	case 0xff1b: return SMOL2D_KEY_ESC;
	case 0xffe3: case 0xffe4: return SMOL2D_KEY_CTRL;
	case 0xffe1: case 0xffe2: return SMOL2D_KEY_SHIFT;
	case 0xffe9: case 0xffea: return SMOL2D_KEY_ALT;
	case 0xff09: return SMOL2D_KEY_TAB;
	case 'y': case 'Y': return SMOL2D_KEY_Y;
	case 'n': case 'N': return SMOL2D_KEY_N;
	}
	return SMOL2D_KEY_OTHER;
}

int smol2d_getkey(void *backend_cntx, enum smol2d_key *key, int *down)
{
	struct smol2d_event ev;
	int rc;

	if (!key || !down)
		return -1;
	while ((rc = smol2d_getevent(backend_cntx, &ev)) == 1) {
		if (ev.type != SMOL2D_EV_KEY)
			continue;
		*key = whichkey(ev.keysym);
		*down = ev.down;
		return 1;
	}
	return rc;
}

int smol2d_waitkey(void *backend_cntx, unsigned int timeout)
{
	struct vnc_backend *be = backend_cntx;
	uint64_t end = now_ns() + (uint64_t)timeout * 1000000ull;

	if (!be)
		return -1;
	do {
		for (unsigned int i = be->qt; i != be->qh; i = (i + 1) % QUEUE)
			if (be->q[i].type == SMOL2D_EV_KEY && be->q[i].down)
				return 1;
		if (smol2d_poll(be, timeout ? 5 : 0) < 0)
			return -1;
	} while (timeout && now_ns() < end);
	for (unsigned int i = be->qt; i != be->qh; i = (i + 1) % QUEUE)
		if (be->q[i].type == SMOL2D_EV_KEY && be->q[i].down)
			return 1;
	return 0;
}

int smol2d_pointer(void *backend_cntx, int relative, int hide_cursor)
{
	struct vnc_backend *be = backend_cntx;

	if (!be)
		return -1;
	smolrfb_hide_cursor(&be->rfb, hide_cursor);
	smolrfb_pointer_relative(&be->rfb, relative);
	return 0;
}

/* ---- sound ------------------------------------------------------------- */

int smol2d_audio_open(void *backend_cntx, double rate)
{
	struct vnc_backend *be = backend_cntx;

	if (!be || rate <= 0)
		return -1;
	if (!be->ap) {
		be->ap = malloc(sizeof(*be->ap));
		if (!be->ap)
			return -1;
	}
	smolrfb_apipe_init(be->ap, rate, 48000, 60);
	return 0;
}

int smol2d_audio_write(void *backend_cntx, const int16_t *lr, size_t frames)
{
	struct vnc_backend *be = backend_cntx;

	if (!be || !be->ap)
		return -1;
	smolrfb_apipe_in(be->ap, lr, frames);
	return 0;
}

void smol2d_audio_gap(void *backend_cntx)
{
	struct vnc_backend *be = backend_cntx;

	if (be && be->ap)
		smolrfb_apipe_discont(be->ap);
}

int smol2d_audio_stats(void *backend_cntx, double *fill_ms)
{
	struct vnc_backend *be = backend_cntx;

	if (!be || !be->ap)
		return -1;
	if (fill_ms)
		*fill_ms = smolrfb_apipe_fill(be->ap) * 1000.0 /
			   (be->ap->in_rate > 0 ? be->ap->in_rate : 1);
	return 0;
}

/* ---- set up ------------------------------------------------------------ */

static int texinit(struct vnc_backend *be, struct vnc_tex *t, unsigned int w, unsigned int h)
{
	t->px = calloc((size_t)w * h, be->bpp);
	if (!t->px)
		return -1;
	t->tex.w = w;
	t->tex.h = h;
	t->stride = w * be->bpp;
	t->key = -1;
	return 0;
}

/* the viewers' copy of the frame, at the backbuffer's size */
static int fbsize(struct vnc_backend *be, unsigned int w, unsigned int h)
{
	size_t n = (size_t)w * h;

	if (n > be->fbcap) {
		uint32_t *fb = calloc(n, 4), *prev = calloc(n, 4);

		if (!fb || !prev) {
			free(fb);
			free(prev);
			return -1;
		}
		free(be->fb);
		free(be->prev);
		be->fb = fb;
		be->prev = prev;
		be->fbcap = n;
	}
	be->have_prev = 0;
	return 0;
}

int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs)
{
	struct vnc_backend *be;
	struct smolrfb_input in = { 0 };
	const char *e;
	int port = DEFAULT_PORT, rc;
	unsigned int w = DEFAULT_WIDTH, h = DEFAULT_HEIGHT;

	if (!backend_cntx || !smol2d_cs_bpp(cs))
		return -1;
	be = calloc(1, sizeof(*be));
	if (!be)
		return -1;
	/* the viewer is a true colour display: every indexed space is C8 here */
	if (smol2d_cs_indexed(cs))
		cs = SMOL2D_CS_C8;
	be->cs = cs;
	be->bpp = smol2d_cs_bpp(cs);
	if ((e = getenv("SMOL2D_VNC")) && atoi(e) > 0)
		port = atoi(e);
	if ((e = getenv("SMOL2D_VNC_SIZE")) &&
	    (sscanf(e, "%ux%u", &w, &h) != 2 || !w || !h ||
	     w > SMOLRFB_MAX_DIM || h > SMOLRFB_MAX_DIM)) {
		fprintf(stderr, "smol2d: SMOL2D_VNC_SIZE=%s is not a size up to %ux%u\n",
			e, SMOLRFB_MAX_DIM, SMOLRFB_MAX_DIM);
		goto err;
	}
	if (texinit(be, &be->bb, w, h) || fbsize(be, w, h))
		goto err;
	be->bb.builtin = 1;

	in.key = on_key;
	in.pointer_c = on_pointer;
	in.user = be;
	rc = smolrfb_open(&be->rfb, getenv("SMOL2D_VNC_BIND"), port, (int)w, (int)h,
			  getenv("SMOL2D_VNC_NAME") ? getenv("SMOL2D_VNC_NAME") : "smol2d", &in);
	if (rc < 0) {
		fprintf(stderr, "smol2d: VNC on port %d: %s\n", port, strerror(-rc));
		goto err;
	}
	smolrfb_framebuffer(&be->rfb, be->fb);
	be->t0 = now_ns();
	*backend_cntx = be;
	return 0;
err:
	free(be->bb.px);
	free(be->fb);
	free(be->prev);
	free(be);
	return -1;
}

int smol2d_init_surfaces(void **backend_cntx, enum smol2d_colourspace cs,
			 const struct smol2d_surface *surfaces, unsigned int nsurfaces)
{
	(void)backend_cntx;
	(void)cs;
	(void)surfaces;
	(void)nsurfaces;
	return -1;	/* a socket has no surfaces of anybody else's */
}

void smol2d_close(void *backend_cntx)
{
	struct vnc_backend *be = backend_cntx;

	if (!be)
		return;
	smolrfb_close(&be->rfb);
	free(be->ap);
	free(be->bb.px);
	free(be->fb);
	free(be->prev);
	free(be);
}

int smol2d_resize(void *backend_cntx, unsigned int w, unsigned int h)
{
	struct vnc_backend *be = backend_cntx;
	size_t n = (size_t)w * h;
	uint32_t *fb, *prev;
	struct vnc_tex t;

	if (!be || !w || !h || w > SMOLRFB_MAX_DIM || h > SMOLRFB_MAX_DIM)
		return -1;
	fb = be->fb;
	prev = be->prev;
	if (w == be->bb.tex.w && h == be->bb.tex.h)
		return 0;
	if (texinit(be, &t, w, h))
		return -1;

	/* the old framebuffer stays smolrfb's until it takes the new size */
	if (n > be->fbcap) {
		fb = calloc(n, 4);
		prev = calloc(n, 4);
		if (!fb || !prev)
			goto err;
	}
	if (smolrfb_resize(&be->rfb, (int)w, (int)h, fb) != 0)
		goto err;
	if (fb != be->fb) {
		free(be->fb);
		free(be->prev);
		be->fb = fb;
		be->prev = prev;
		be->fbcap = n;
	}

	free(be->bb.px);
	be->bb.px = t.px;
	be->bb.stride = t.stride;
	be->bb.tex.w = w;
	be->bb.tex.h = h;
	be->have_prev = 0;
	return 0;

err:
	if (fb != be->fb) {
		free(fb);
		free(prev);
	}
	free(t.px);
	return -1;
}

int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	(void)backend_cntx;
	(void)w;
	(void)h;
	return -1;	/* the viewer scales, if anybody does */
}

int smol2d_setrotation(void *backend_cntx, unsigned int degrees)
{
	return backend_cntx && degrees == 0 ? 0 : -1;
}

int smol2d_park(void *backend_cntx)
{
	return backend_cntx ? 0 : -1;
}

int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette)
{
	struct vnc_backend *be = backend_cntx;

	if (!be || !palette)
		return -1;
	for (int i = 0; i < 256; i++)
		be->clut[i] = ((uint32_t)palette->colours[i].r << 16) |
			      ((uint32_t)palette->colours[i].g << 8) | palette->colours[i].b;
	be->have_prev = 0;
	return 0;
}

/* ---- drawing ----------------------------------------------------------- */

struct smol2d_tex *smol2d_getbackbuffer(void *backend_cntx)
{
	struct vnc_backend *be = backend_cntx;

	return be ? &be->bb.tex : NULL;
}

int smol2d_tex_create(void *backend_cntx, struct smol2d_tex **tex, unsigned int width,
		      unsigned int height)
{
	struct vnc_backend *be = backend_cntx;
	struct vnc_tex *t;

	if (!be || !tex || !width || !height)
		return -1;
	t = calloc(1, sizeof(*t));
	if (!t || texinit(be, t, width, height)) {
		free(t);
		return -1;
	}
	*tex = &t->tex;
	return 0;
}

void smol2d_tex_destroy(void *backend_cntx, struct smol2d_tex *tex)
{
	struct vnc_tex *t = (struct vnc_tex *)tex;

	(void)backend_cntx;
	if (!t || t->builtin)
		return;
	free(t->px);
	free(t);
}

uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride)
{
	struct vnc_tex *t = (struct vnc_tex *)tex;

	if (!backend_cntx || !t || !stride)
		return NULL;
	*stride = t->stride;
	return t->px;
}

/* present() compares every row against the last frame, so nothing to note */
int smol2d_tex_touch(void *backend_cntx, struct smol2d_tex *tex,
		     const struct smol2d_rect *rect)
{
	return backend_cntx && tex && rect ? 0 : -1;
}

int smol2d_tex_load(void *backend_cntx, struct smol2d_tex *tex, const uint8_t *pixels)
{
	struct vnc_backend *be = backend_cntx;
	struct vnc_tex *t = (struct vnc_tex *)tex;

	if (!be || !t || !pixels)
		return -1;
	memcpy(t->px, pixels, (size_t)t->stride * t->tex.h);
	return 0;
}

int smol2d_setclip(void *backend_cntx, const struct smol2d_rect *clip)
{
	struct vnc_backend *be = backend_cntx;

	if (!be)
		return -1;
	be->hasclip = clip != NULL;
	if (clip)
		be->clip = *clip;
	return 0;
}

int smol2d_mask_create(void *backend_cntx, struct smol2d_mask **mask, unsigned int width,
		       unsigned int height)
{
	struct smol2d_mask *m;

	if (!backend_cntx || !mask || !width || !height)
		return -1;
	m = calloc(1, sizeof(*m));
	if (!m)
		return -1;
	m->stride = (width + 7) / 8;
	m->bits = calloc(m->stride, height);
	if (!m->bits) {
		free(m);
		return -1;
	}
	m->w = width;
	m->h = height;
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
	struct vnc_backend *be = backend_cntx;

	if (!be)
		return -1;
	be->mask = mask;
	return 0;
}

int smol2d_tex_clear(void *backend_cntx, struct smol2d_tex *tex, const struct smol2d_colour *colour)
{
	struct vnc_backend *be = backend_cntx;
	struct vnc_tex *t = (struct vnc_tex *)tex;
	int x = 0, y = 0;
	unsigned int w, h;

	if (!be || !t || !colour)
		return -1;
	w = t->tex.w;
	h = t->tex.h;
	if (be->hasclip) {
		x = be->clip.x;
		y = be->clip.y;
		w = be->clip.w;
		h = be->clip.h;
	}
	smol2d_px_fill_masked(t->px, t->tex.w, t->tex.h, t->stride, be->bpp, x, y, w, h,
			      smol2d_colour_pixel(be->cs, colour), be->mask);
	return 0;
}

int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key)
{
	struct vnc_backend *be = backend_cntx;
	struct vnc_tex *t = (struct vnc_tex *)tex;

	if (!be || !t)
		return -1;
	if (key >= 0 && be->bpp < 4 && (unsigned int)key >> (be->bpp * 8))
		return -1;
	t->key = key;
	return 0;
}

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

static void blit(struct vnc_backend *be, struct vnc_tex *dst, const struct vnc_tex *src,
		 const struct smol2d_rect *from, int x, int y, unsigned int flip,
		 enum smol2d_rop rop, const struct smol2d_mask *mask)
{
	smol2d_px_blit_masked(dst->px, dst->tex.w, dst->tex.h, dst->stride, src->px,
			      src->stride, (unsigned int)from->x, (unsigned int)from->y,
			      from->w, from->h, be->bpp, x, y, src->key, flip, rop, mask);
}

int smol2d_tex_renderto(void *backend_cntx, struct smol2d_tex *tex, struct smol2d_drawlist *drawlist)
{
	struct vnc_backend *be = backend_cntx;
	struct vnc_tex *t = (struct vnc_tex *)tex;

	if (!be || !t || !drawlist)
		return -1;
	for (unsigned int i = 0; i < drawlist->nsprites; i++) {
		const struct smol2d_sprite *s = drawlist->sprites[i];
		struct smol2d_rect from;

		if (!s || !s->tex)
			continue;
		if (resolvefrom(&from, &s->from, s->tex->w, s->tex->h))
			continue;
		blit(be, t, (const struct vnc_tex *)s->tex, &from, s->x, s->y, s->flip,
		     SMOL2D_ROP_COPY, NULL);
	}
	return 0;
}

struct smol2d_pipeline {
	struct smol2d_op *ops;
	struct smol2d_rect *from;
	unsigned int nops;
};

int smol2d_pipeline_create(void *backend_cntx, const struct smol2d_op *ops, unsigned int nops,
			   struct smol2d_pipeline **pipeline)
{
	struct smol2d_pipeline *p;

	if (!backend_cntx || !pipeline || (!ops && nops))
		return -1;
	p = calloc(1, sizeof(*p));
	if (!p)
		return -1;
	p->ops = calloc(nops ? nops : 1, sizeof(*p->ops));
	p->from = calloc(nops ? nops : 1, sizeof(*p->from));
	if (!p->ops || !p->from)
		goto err;
	if (nops)
		memcpy(p->ops, ops, nops * sizeof(*ops));
	p->nops = nops;
	for (unsigned int i = 0; i < nops; i++) {
		if (!ops[i].dst)
			goto err;
		if (ops[i].type == SMOL2D_OP_BLIT &&
		    (!ops[i].blit.src ||
		     resolvefrom(&p->from[i], &ops[i].blit.from, ops[i].blit.src->w,
				 ops[i].blit.src->h)))
			goto err;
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
	struct vnc_backend *be = backend_cntx;

	if (!be || !pipeline)
		return -1;
	for (unsigned int i = 0; i < pipeline->nops; i++) {
		const struct smol2d_op *op = &pipeline->ops[i];
		struct vnc_tex *dst = (struct vnc_tex *)op->dst;

		if (op->type == SMOL2D_OP_FILL) {
			if (op->fill.rect.w && op->fill.rect.h)
				smol2d_px_fill_masked(dst->px, dst->tex.w, dst->tex.h, dst->stride,
						      be->bpp, op->fill.rect.x, op->fill.rect.y,
						      op->fill.rect.w, op->fill.rect.h,
						      smol2d_colour_pixel(be->cs, &op->fill.colour),
						      op->mask);
		} else {
			blit(be, dst, (const struct vnc_tex *)op->blit.src, &pipeline->from[i],
			     op->blit.x, op->blit.y, op->blit.flip, op->rop, op->mask);
		}
	}
	return 0;
}

void smol2d_pipeline_destroy(void *backend_cntx, struct smol2d_pipeline *pipeline)
{
	(void)backend_cntx;
	if (!pipeline)
		return;
	free(pipeline->ops);
	free(pipeline->from);
	free(pipeline);
}

/* ---- the frame ----------------------------------------------------------- */

uint64_t smol2d_getticks(void *backend_cntx)
{
	struct vnc_backend *be = backend_cntx;

	return be ? (now_ns() - be->t0) / 1000000ull : 0;
}

int smol2d_setframerate(void *backend_cntx, unsigned int fps)
{
	struct vnc_backend *be = backend_cntx;

	if (!be)
		return -1;
	be->period = fps ? 1000000000ull / fps : 0;
	be->next = now_ns() + be->period;
	return 0;
}

/* One backbuffer pixel as the viewers want it, 0x00RRGGBB */
static uint32_t rgb(const struct vnc_backend *be, const uint8_t *p)
{
	uint32_t v, r, g, b;

	switch (be->cs) {
	case SMOL2D_CS_C8:
	case SMOL2D_CS_C8_EMULATED:
	case SMOL2D_CS_C8_PACKED:
		return be->clut[*p];
	case SMOL2D_CS_RGB565:
		v = *(const uint16_t *)p;
		r = (v >> 11) & 31; g = (v >> 5) & 63; b = v & 31;
		return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
	case SMOL2D_CS_ARGB4444:
		v = *(const uint16_t *)p;
		return ((v >> 8) & 15) * 0x110000u | ((v >> 4) & 15) * 0x1100u | (v & 15) * 0x11u;
	case SMOL2D_CS_ARGB1555:
		v = *(const uint16_t *)p;
		r = (v >> 10) & 31; g = (v >> 5) & 31; b = v & 31;
		return ((r << 3 | r >> 2) << 16) | ((g << 3 | g >> 2) << 8) | (b << 3 | b >> 2);
	case SMOL2D_CS_ARGB8888:
		/* the bottom of a display is opaque: alpha is for planes above */
		return *(const uint32_t *)p & 0x00ffffffu;
	}
	return 0;
}

int smol2d_present(void *backend_cntx)
{
	struct vnc_backend *be = backend_cntx;
	unsigned int w, h, y;
	int y0 = -1;

	if (!be)
		return -1;
	w = be->bb.tex.w;
	h = be->bb.tex.h;
	for (y = 0; y < h; y++) {
		const uint8_t *s = be->bb.px + (size_t)y * be->bb.stride;
		uint32_t *d = be->fb + (size_t)y * w;

		if (be->cs == SMOL2D_CS_ARGB8888) {
			for (unsigned int x = 0; x < w; x++)
				d[x] = ((const uint32_t *)s)[x] & 0x00ffffffu;
		} else {
			for (unsigned int x = 0; x < w; x++)
				d[x] = rgb(be, s + (size_t)x * be->bpp);
		}
	}
	/* only the rows that changed: a raw frame is a megabyte or two, and the
	   sound queues behind it */
	for (y = 0; y <= h; y++) {
		int ch = y < h && (!be->have_prev ||
				   memcmp(be->fb + (size_t)y * w, be->prev + (size_t)y * w,
					  (size_t)w * 4));

		if (ch && y0 < 0)
			y0 = (int)y;
		if (!ch && y0 >= 0) {
			smolrfb_damage(&be->rfb, 0, y0, (int)w, (int)y - y0);
			y0 = -1;
		}
	}
	memcpy(be->prev, be->fb, (size_t)w * h * 4);
	be->have_prev = 1;
	smolrfb_framebuffer(&be->rfb, be->fb);
	serve_audio(be);
	if (smolrfb_poll(&be->rfb, 0) < 0)
		return -1;

	if (be->period) {
		uint64_t now = now_ns();

		while (now < be->next) {
			smol2d_poll(be, (unsigned int)((be->next - now) / 1000000ull));
			now = now_ns();
		}
		be->next += be->period;
		if (now > be->next)
			be->next = now + be->period;
	}
	return 0;
}
