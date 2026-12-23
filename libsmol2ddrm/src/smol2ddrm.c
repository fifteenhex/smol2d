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
#ifdef SMOL2D_HAVE_VEU
#include "veu.h"
#endif

#include <smoldrm.h>
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <smolinput.h>

#include <smol2d.h>
#include <smol2d_keys.h>

#ifdef SMOL2D_HAVE_SMOLBUS
#include <smolbus.h>
#endif

#ifdef SMOL2D_HAVE_GE
#include <libge.h>
#endif

/*
 * Scanout buffers. Two when this owns the display and flips between them; up to
 * four when somebody else owns it and hands over a ring, which the daemon makes
 * three of.
 */
#define NBUFFERS	4

/*
 * What has changed since a scan-out buffer was last written. Each buffer keeps
 * its own list: the one about to be written was last brought up to date a
 * whole turn of the ring ago, so it needs everything drawn since then and not
 * just this frame's worth. present() moves only those rectangles, which on a
 * slow bus is most of the frame time, and tells the kernel the same list.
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

struct drm_backend;
static void ring_open(struct drm_backend *be);
static int ring_live(struct drm_backend *be);
static void ring_wait(struct drm_backend *be, unsigned int next);
static void ring_show(struct drm_backend *be, unsigned int index);

/*
 * A surface. The backbuffer, a texture and a scan-out buffer are all one of
 * these, so the paths that draw into them are the same paths.
 *
 * One the 2D engine can reach is a dumb buffer: mapped for the CPU, exported
 * and registered with the engine, so either can work on it. A dumb buffer is
 * write-combining memory, which the CPU writes to as fast as anything but
 * reads back slowly, so a surface that the engine cannot reach is kept in
 * plain memory instead and the CPU does whatever is asked of it there.
 *
 * A surface somebody else owns is a dma-buf fd: mapped for the CPU, and
 * registered with the engine by the fd, since there is no GEM handle of ours
 * to export.
 */
struct drm_tex {
	struct smol2d_tex tex;
	uint8_t *pixels;
	unsigned int stride;
	/*
	 * What the pixels in *this* buffer are, which is not always what the
	 * session draws in: an imported surface is whatever its owner made it,
	 * and a C8 session on a display with no indexed plane scans out in RGB565.
	 * The engine has to be told the truth about both ends of a blit or it
	 * writes the right pixels at the wrong size.
	 */
	uint32_t fourcc;
	int key;
	bool builtin;
	bool dumb;
	struct smoldrm_dumbbuffer buffer;
	/* -1 unless imported, and then the owner's fd and how much is mapped */
	int dmabuf;
	size_t mapped;
#ifdef SMOL2D_HAVE_GE
	/* 0 when the engine cannot reach it */
	struct libge_surface ge;
#endif
};

struct drm_backend {
	int card;
	/*
	 * Whether the display is ours: DRM master, the mode, the plane and the
	 * flipping between two scan-out buffers. When it is somebody else's we
	 * have one of their surfaces and present() is the pass into it, and the
	 * card - if it opened at all - is only for allocating surfaces the
	 * engine can reach.
	 */
	bool owned;
	uint32_t conn_id;
	uint32_t crtc_id;
	struct drm_mode_modeinfo mode;
	enum smol2d_colourspace cs;
	unsigned int bpp;
	struct drm_tex scanout[NBUFFERS];
	unsigned int nscanout;
	unsigned int back;
	struct damage damage[NBUFFERS];
	/* the driver has no dirty handler, so stop telling it */
	bool nodirty;
	/*
	 * Which scan-out buffer the panel is reading, and whether flipping is
	 * still on. A driver that refuses to flip used to get a modeset a
	 * frame, which on e17 is a tenth of a second whether or not anything
	 * was drawn; now the first refusal is the last one asked for, and from
	 * then on the frame goes into the buffer on the panel and tears, which
	 * is what every machine did before page flipping existed.
	 */
	unsigned int front;
	bool noflip;
	bool novblank;
	bool verbose;
	/* a flip has been asked for and its completion event not yet read */
	bool flipping;
	/*
	 * SMOL2D_CS_C8_EMULATED: an indexed session that never asks for an
	 * indexed scan-out buffer, the palette always applied on the way out.
	 * SMOL2D_CS_C8_PACKED: the same, but the host at the other end of the
	 * display expands it (SMOL2D_C8P_MAGIC): `scale` is how much it blows
	 * the backbuffer up by, `packed_len` how much of the buffer the last
	 * frame took. Both are a C8 session as far as anything else here is
	 * concerned.
	 */
	bool emulated;
	bool packed;
	unsigned int scale;
	size_t packed_len;
#ifdef SMOL2D_HAVE_SMOLBUS
	/*
	 * When the display's owner hands over a ring rather than one buffer, it
	 * also says where to tell it a buffer is finished and where it will
	 * answer with the one now on the panel. Without that a frame has to be
	 * drawn into whatever the panel is reading, which is what tearing is.
	 */
	struct smolbus bus;
	uint32_t showtopic;
	uint32_t paneltopic;
	bool onbus;
	bool haveonpanel;
	unsigned int onpanel;
	unsigned int waited;
	unsigned int failedshow;
#endif
	/*
	 * 8 when the display scans indexed colour out itself and the palette is
	 * the CRTC's CLUT, 16 when it cannot and present() has to put the frame
	 * through lut16 on the way out. The colourspace's own depth for true
	 * colour.
	 */
	uint8_t scanoutbpp;
	uint16_t lut16[256];
	uint32_t lut32[256];
	bool rot180;
	struct drm_tex backbuffer;
	struct smol2d_rect clip;
	bool hasclip;
	const struct smol2d_mask *mask;
	uint64_t start;
	uint64_t period;
	uint64_t nextframe;

	/* the keyboard, if the machine has one; getkey() says nothing without */
	struct smolinput_keyboard keyboard;
	bool haskeyboard;

	/*
	 * A backbuffer smaller than the display, stretched on the way out.
	 * scaling says it is; the VEU does the stretch where there is one,
	 * reading a palette-expanded copy out of its own memory and writing
	 * straight into the scan-out buffer, which is why their physical
	 * addresses are kept here.
	 */
	bool scaling;
#ifdef SMOL2D_HAVE_VEU
	struct veu *veu;
	void *stage;
	uint32_t stage_phys;
	uint32_t scanout_phys[NBUFFERS];
#endif

#ifdef SMOL2D_HAVE_GE
	struct ge_cntx ge;
	bool hasge;
	uint32_t fourcc;
	unsigned int geminpixels;
	unsigned int gefailures;
	/* the present blit compiled once per scan-out buffer, 0 while it is not */
	uint32_t presentjob[NBUFFERS];
	bool presentjobrot180;
#endif
};

static uint32_t csfourcc(enum smol2d_colourspace cs);

/*
 * SMOL2D_DRM_MODE=WxH picks a mode other than the connector's preferred one.
 *
 * Worth having wherever the frame is built by the processor, because every
 * pixel of it is then written across whatever bus the card is on.  On a
 * PowerMac G5 with a GeForce on plain PCI, presenting 1920x1080 costs about
 * 48 ms - four megabytes a frame at bus speed - and the same program at
 * 1280x720 costs less than half that, which is the difference between
 * fifteen frames a second and thirty.  Nothing else in the frame changes.
 *
 * An exact match or nothing: falling back to a different size silently would
 * be worse than ignoring the request.
 */
/*
 * SMOL2D_MODE=<w>x<h>[@<hz>] is the same, with a rate: without one the
 * highest at that size wins (the name the A4000 line used for it).
 */
static int wantedmode(const struct drm_mode_get_connector *conn,
		      struct drm_mode_modeinfo *mode)
{
	const char *want = getenv("SMOL2D_DRM_MODE");
	struct drm_mode_modeinfo *m;
	unsigned int w, h, hz = 0, i;
	int found = 0;

	if (!want || !want[0])
		want = getenv("SMOL2D_MODE");
	if (!want || sscanf(want, "%ux%u@%u", &w, &h, &hz) < 2)
		return -1;

	smoldrm_foreach_conn_mode(i, conn, m) {
		if (m->hdisplay != w || m->vdisplay != h)
			continue;
		if (hz && m->vrefresh != hz)
			continue;
		if (!found || m->vrefresh > mode->vrefresh)
			memcpy(mode, m, sizeof(*mode));
		found = 1;
	}
	if (found)
		return 0;

	fprintf(stderr, "smol2d: no %ux%u mode on this output, using the "
		"preferred one\n", w, h);
	return -1;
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

		/* First mode is the preferred one */
		memcpy(mode, SMOLDRM_CAST_FROM_DRM_PTR(conn.modes_ptr), sizeof(*mode));
		wantedmode(&conn, mode);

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

/* Every scan-out buffer has to hear: they all have to catch up eventually */
static void damaged(struct drm_backend *be, const struct smol2d_tex *tex,
		    int x, int y, unsigned int w, unsigned int h)
{
	struct smol2d_rect rect;
	unsigned int i;

	if (tex != &be->backbuffer.tex)
		return;

	/* the same clipping the fills do, so this is what really got painted */
	if (!smol2d_rect_clip(&x, &y, &w, &h, be->backbuffer.tex.w,
			      be->backbuffer.tex.h))
		return;

	rect.x = x;
	rect.y = y;
	rect.w = w;
	rect.h = h;

	for (i = 0; i < be->nscanout; i++) {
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
		if (d->area >= (unsigned long)be->backbuffer.tex.w *
			       be->backbuffer.tex.h) {
			d->all = true;
			d->n = 0;
			d->area = 0;
		}
	}
}

/* Something every buffer shows has changed: the palette, the way round */
static void damage_all(struct drm_backend *be)
{
	unsigned int i;

	for (i = 0; i < be->nscanout; i++) {
		be->damage[i].all = true;
		be->damage[i].n = 0;
		be->damage[i].area = 0;
	}
}

static void damage_reset(struct damage *d)
{
	d->n = 0;
	d->area = 0;
	d->all = false;
}

/*
 * The software paths. C8 goes through the C8 helpers it always has, so an
 * indexed session is the same code it was before there was anything else.
 */
static void sw_fill(const struct drm_backend *be, struct drm_tex *dst,
		    int x, int y, unsigned int w, unsigned int h,
		    uint32_t pixel, const struct smol2d_mask *mask)
{
	if (be->bpp == 1)
		smol2d_c8_fill_masked(dst->pixels, dst->tex.w, dst->tex.h,
				      dst->stride, x, y, w, h, (uint8_t)pixel,
				      mask);
	else
		smol2d_px_fill_masked(dst->pixels, dst->tex.w, dst->tex.h,
				      dst->stride, be->bpp, x, y, w, h, pixel,
				      mask);
}

/*
 * A rectangle from of src onto dst at x, y. The whole of a texture, the right
 * way up, straight on, is a memcpy a row where there is no key, and that is
 * what most sprites are, so it stays the plain blit; the rest - a frame out of
 * a sheet, a flip, a raster op, a mask - is the general one.
 */
static void sw_blit(const struct drm_backend *be, struct drm_tex *dst,
		    const struct drm_tex *src, const struct smol2d_rect *from,
		    int x, int y, int key, unsigned int flip,
		    enum smol2d_rop rop, const struct smol2d_mask *mask)
{
	if (!flip && rop == SMOL2D_ROP_COPY && !mask && x >= 0 && y >= 0 &&
	    !from->x && !from->y && from->w == src->tex.w &&
	    from->h == src->tex.h) {
		if (be->bpp == 1)
			smol2d_c8_blit(dst->pixels, dst->tex.w, dst->tex.h,
				       src->pixels, src->tex.w, src->tex.h,
				       (unsigned int)x, (unsigned int)y, key);
		else
			smol2d_px_blit(dst->pixels, dst->tex.w, dst->tex.h,
				       dst->stride, src->pixels, src->tex.w,
				       src->tex.h, src->stride, be->bpp,
				       (unsigned int)x, (unsigned int)y, key);
		return;
	}

	if (be->bpp == 1)
		smol2d_c8_blit_masked(dst->pixels, dst->tex.w, dst->tex.h,
				      dst->stride, src->pixels, src->stride,
				      (unsigned int)from->x, (unsigned int)from->y,
				      from->w, from->h, x, y, key, flip, rop, mask);
	else
		smol2d_px_blit_masked(dst->pixels, dst->tex.w, dst->tex.h,
				      dst->stride, src->pixels, src->stride,
				      (unsigned int)from->x, (unsigned int)from->y,
				      from->w, from->h, be->bpp, x, y, key, flip,
				      rop, mask);
}

/*
 * A source rectangle of nothing means the whole texture. Whatever it says, it
 * has to be inside the texture: a pipeline that would read past the end of one
 * is refused when it is made ready rather than when it runs, and a sprite that
 * would is left out.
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
	    (unsigned int)from->x + from->w > w ||
	    (unsigned int)from->y + from->h > h)
		return -1;

	*to = *from;
	return 0;
}

/*
 * The GE. Everything here compiles away without libge, and with it every
 * entry point still asks ge_usable() first, so a session without the engine
 * - no device, an indexed colourspace, a surface it cannot reach, an op it
 * cannot do - is the software paths above and nothing else.
 */
#ifdef SMOL2D_HAVE_GE

/*
 * Fewer pixels than this and the trip to the engine costs more than the paint:
 * a job is an ioctl that programs the engine and waits for it to finish, and
 * the CPU fills a one pixel wide column or a glyph sized sprite in less time
 * than that takes. SMOL2D_GE_MIN_PIXELS in the environment overrides it, so
 * the line can be found on a real device without a rebuild.
 */
#define GE_MIN_PIXELS		4096

/*
 * Jobs that fail in a row before the engine is given up on for the session.
 * One failure is replayed on the CPU and reported; an engine that fails every
 * job - wedged, or a driver that turns out not to like something about these
 * surfaces - would otherwise cost a timeout a job for ever.
 */
#define GE_MAX_FAILURES		8

/*
 * The engine's vertex registers are 12 bits, 4079 across and 4095 down, and
 * its pitch registers 13 bits. A surface past those is one it cannot reach.
 */
#define GE_MAX_W		4080
#define GE_MAX_H		4096
#define GE_MAX_PITCH		8191

static bool ge_register(struct drm_backend *be, struct drm_tex *t)
{
	uint32_t handle;
	int ret;

	if (!be->hasge)
		return false;

	if (t->tex.w > GE_MAX_W || t->tex.h > GE_MAX_H || t->stride > GE_MAX_PITCH)
		return false;

	if (t->dumb)
		ret = libge_register_gem(&be->ge, be->card, t->buffer.dmcb.handle,
					 &handle);
	else if (t->dmabuf >= 0)
		ret = libge_register_buffer(&be->ge, t->dmabuf, &handle);
	else
		return false;

	if (ret)
		return false;

	t->ge.handle = handle;
	t->ge.width = t->tex.w;
	t->ge.height = t->tex.h;
	t->ge.pitch = t->stride;
	t->ge.fourcc = t->fourcc ? t->fourcc : be->fourcc;

	return true;
}

static void ge_unregister(struct drm_backend *be, struct drm_tex *t)
{
	if (!t->ge.handle)
		return;

	/* closing the device dropped every handle with it */
	if (be->ge.fd >= 0)
		libge_unregister_buffer(&be->ge, t->ge.handle);
	t->ge.handle = 0;
}

static inline bool ge_active(const struct drm_backend *be)
{
	return be->hasge;
}

static bool ge_reaches(const struct drm_backend *be, const struct drm_tex *src,
		       const struct drm_tex *dst)
{
	return be->hasge && dst->ge.handle && (!src || src->ge.handle);
}

static void ge_freepresentjobs(struct drm_backend *be)
{
	unsigned int i;

	for (i = 0; i < NBUFFERS; i++) {
		if (be->presentjob[i])
			libge_free_job(&be->ge, be->presentjob[i]);
		be->presentjob[i] = 0;
	}
}

static void ge_close(struct drm_backend *be)
{
	unsigned int i;

	/* the device, not hasge: an engine given up on is still open */
	if (be->ge.fd < 0)
		return;

	ge_freepresentjobs(be);
	for (i = 0; i < be->nscanout; i++)
		ge_unregister(be, &be->scanout[i]);
	ge_unregister(be, &be->backbuffer);
	libge_close(&be->ge);
	be->ge.fd = -1;
	be->hasge = false;
}

/* Why the engine is not in use, or NULL when it is */
static const char *ge_open(struct drm_backend *be)
{
	unsigned int i;

	/* the engine speaks RGB only; there is no C8 in it */
	if (be->cs == SMOL2D_CS_C8)
		return "not a GE colourspace";
	be->fourcc = csfourcc(be->cs);

	if (getenv("SMOL2D_NOGE"))
		return "SMOL2D_NOGE is set";

	if (libge_open(&be->ge))
		return "no GE device";

	/*
	 * Surfaces are registered once and referred to by handle after that;
	 * the original ABI maps and unmaps both buffers on every job, which
	 * is most of the cost of a small one.
	 */
	if (!libge_has_buffer_registration(&be->ge)) {
		libge_close(&be->ge);
		be->ge.fd = -1;
		return "GE driver has no buffer registration";
	}

	be->hasge = true;
	be->geminpixels = GE_MIN_PIXELS;
	if (getenv("SMOL2D_GE_MIN_PIXELS"))
		be->geminpixels = (unsigned int)atoi(getenv("SMOL2D_GE_MIN_PIXELS"));

	for (i = 0; i < be->nscanout; i++) {
		if (!ge_register(be, &be->scanout[i])) {
			ge_close(be);
			return "scan-out buffer is out of the GE's reach";
		}
	}

	return NULL;
}

/*
 * Whether a fill of w x h is worth the engine. A blit is not asked: its source
 * is a dumb buffer, which the CPU would read a slow pixel at a time, so a blit
 * the engine can reach always goes to it.
 */
static bool ge_usable(const struct drm_backend *be, const struct drm_tex *src,
		      const struct drm_tex *dst, unsigned int w, unsigned int h)
{
	return ge_reaches(be, src, dst) && w * h >= be->geminpixels;
}

/*
 * Ops are gathered up and handed over together: a job takes a list of them
 * against one source and one destination, and the ioctl is the expensive
 * part. A batch is flushed when it is full, when the surfaces change, before
 * anything is drawn on the CPU - so what the CPU draws over lands on top, as
 * it would have - and at the end of the call that gathered it.
 */
struct ge_batch {
	struct mstar_ge_opdata ops[MSTAR_GE_MAX_JOBS];
	unsigned int n;
	const struct drm_tex *src;
	struct drm_tex *dst;
};

/* What a batch would have drawn, drawn by the CPU instead */
static void ge_replay(const struct drm_backend *be, const struct ge_batch *batch)
{
	unsigned int i;

	for (i = 0; i < batch->n; i++) {
		const struct mstar_ge_opdata *op = &batch->ops[i];

		if (op->op == MSTAR_GE_OP_RECTFILL) {
			const struct mstar_ge_color *c = &op->rectfill.start_color;
			struct smol2d_colour colour = {
				.chunky = { .r = (uint8_t)c->r, .g = (uint8_t)c->g,
					    .b = (uint8_t)c->b },
				.transparency = (uint8_t)(255 - c->a),
			};

			sw_fill(be, batch->dst, (int)op->rectfill.x0,
				(int)op->rectfill.y0,
				op->rectfill.x1 - op->rectfill.x0 + 1,
				op->rectfill.y1 - op->rectfill.y0 + 1,
				smol2d_colour_pixel(be->cs, &colour), NULL);
		} else if (op->op == MSTAR_GE_OP_BITBLT && batch->src) {
			struct smol2d_rect from = {
				.x = (int)op->bitblt.src_x0,
				.y = (int)op->bitblt.src_y0,
				.w = op->bitblt.dst_x1 - op->bitblt.dst_x0 + 1,
				.h = op->bitblt.dst_y1 - op->bitblt.dst_y0 + 1,
			};
			int key = -1;

			if (op->bitblt.flags & MSTAR_GE_BLIT_SRC_COLORKEY)
				key = (int)op->bitblt.colorkey;

			sw_blit(be, batch->dst, batch->src, &from,
				(int)op->bitblt.dst_x0, (int)op->bitblt.dst_y0,
				key, 0, SMOL2D_ROP_COPY, NULL);
		}
	}
}

static void ge_flush(struct drm_backend *be, struct ge_batch *batch)
{
	int ret;

	if (!batch->n)
		return;

	ret = libge_queue_surfaces(&be->ge, batch->ops, batch->n,
				   batch->src ? &batch->src->ge : NULL,
				   &batch->dst->ge, NULL);
	if (ret) {
		if (!be->gefailures)
			printf("smol2d: GE job failed (%d), drawing it in software\n",
			       ret);
		ge_replay(be, batch);

		if (++be->gefailures >= GE_MAX_FAILURES) {
			printf("smol2d: GE failed %u jobs running, giving up on it\n",
			       be->gefailures);
			be->hasge = false;
		}
	} else {
		be->gefailures = 0;
	}

	batch->n = 0;
}

static struct mstar_ge_opdata *ge_batch_add(struct drm_backend *be,
					    struct ge_batch *batch,
					    const struct drm_tex *src,
					    struct drm_tex *dst)
{
	if (batch->n == MSTAR_GE_MAX_JOBS || batch->src != src || batch->dst != dst)
		ge_flush(be, batch);

	batch->src = src;
	batch->dst = dst;

	return &batch->ops[batch->n++];
}

/* A fill of a rectangle already clipped to the destination */
static void ge_fill(struct drm_backend *be, struct ge_batch *batch,
		    struct drm_tex *dst, unsigned int x, unsigned int y,
		    unsigned int w, unsigned int h,
		    const struct smol2d_colour *colour)
{
	struct mstar_ge_opdata *op = ge_batch_add(be, batch, NULL, dst);

	/*
	 * Corners are inclusive. The alpha is written into the destination as
	 * the fill colour's own, where the format has room for it: the engine
	 * is not blending a fill, it is putting the pixel down, which for an
	 * overlay cleared to nothing is the whole point.
	 */
	libge_filljob_fillrect(op, x, y, x + w - 1, y + h - 1,
			       255 - colour->transparency,
			       colour->chunky.r, colour->chunky.g,
			       colour->chunky.b);
}

/*
 * A blit of w x h of src from sx, sy, already clipped to the destination. The
 * engine has flips of its own but no raster op and no mask, and what a flip
 * does to a sprite clipped at the edge is not something to find out on the
 * device, so those stay with the CPU.
 */
static void ge_blit(struct drm_backend *be, struct ge_batch *batch,
		    struct drm_tex *dst, const struct drm_tex *src,
		    unsigned int sx, unsigned int sy, unsigned int x,
		    unsigned int y, unsigned int w, unsigned int h)
{
	struct mstar_ge_opdata *op = ge_batch_add(be, batch, src, dst);

	/*
	 * A copy, not a blend: RGB565 has no alpha to blend with and an
	 * ARGB8888 texture is carried across as it is. The colour key is a
	 * raw source pixel to the engine as it is to us.
	 */
	if (src->key < 0)
		libge_filljob_blit_copy(op, sx, sy, x, y, x + w - 1, y + h - 1,
					MSTAR_GE_ROTATION_0);
	else
		libge_filljob_blit_colorkey(op, sx, sy, x, y, x + w - 1,
					    y + h - 1, (uint32_t)src->key, true);
}

/*
 * The frame onto a scan-out buffer, turned round if it is to be. The blit is
 * the same every time for a given scan-out buffer, so where the driver can
 * take a job once and fire it afterwards it is compiled on the first frame
 * and fired from then on; otherwise it is queued each frame, which still
 * beats the CPU reading the frame backwards a pixel at a time.
 */
static int ge_present(struct drm_backend *be, struct drm_tex *dst,
		      unsigned int which)
{
	struct mstar_ge_opdata op = { 0 };
	unsigned int rotation = be->rot180 ? MSTAR_GE_ROTATION_180 :
					     MSTAR_GE_ROTATION_0;
	int ret;

	if (be->presentjobrot180 != be->rot180)
		ge_freepresentjobs(be);
	be->presentjobrot180 = be->rot180;

	libge_filljob_blit_copy(&op, 0, 0, 0, 0, dst->tex.w - 1, dst->tex.h - 1,
				rotation);

	if (!be->presentjob[which] && libge_has_compiled_jobs(&be->ge)) {
		if (libge_compile_surfaces(&be->ge, &op, 1, &be->backbuffer.ge,
					   &dst->ge, &be->presentjob[which]))
			be->presentjob[which] = 0;
	}

	if (be->presentjob[which]) {
		ret = libge_fire_job(&be->ge, be->presentjob[which]);
		if (!ret)
			return 0;

		/* whatever it was, the plain job is the next thing to try */
		libge_free_job(&be->ge, be->presentjob[which]);
		be->presentjob[which] = 0;
	}

	ret = libge_queue_surfaces(&be->ge, &op, 1, &be->backbuffer.ge,
				   &dst->ge, NULL);
	if (ret) {
		if (!be->gefailures)
			printf("smol2d: GE present failed (%d), presenting in software\n",
			       ret);
		if (++be->gefailures >= GE_MAX_FAILURES) {
			printf("smol2d: GE failed %u jobs running, giving up on it\n",
			       be->gefailures);
			be->hasge = false;
		}
		return -1;
	}

	be->gefailures = 0;
	return 0;
}

#else /* SMOL2D_HAVE_GE */

struct ge_batch {
	unsigned int n;
};

static inline const char *ge_open(struct drm_backend *be)
{
	(void)be;
	return "built without libge";
}

static inline void ge_close(struct drm_backend *be)
{
	(void)be;
}

static inline bool ge_register(struct drm_backend *be, struct drm_tex *t)
{
	(void)be;
	(void)t;
	return false;
}

static inline void ge_unregister(struct drm_backend *be, struct drm_tex *t)
{
	(void)be;
	(void)t;
}

static inline bool ge_active(const struct drm_backend *be)
{
	(void)be;
	return false;
}

static inline bool ge_reaches(const struct drm_backend *be, const struct drm_tex *src,
			      const struct drm_tex *dst)
{
	(void)be;
	(void)src;
	(void)dst;
	return false;
}

static inline bool ge_usable(const struct drm_backend *be, const struct drm_tex *src,
			     const struct drm_tex *dst, unsigned int w, unsigned int h)
{
	(void)be;
	(void)src;
	(void)dst;
	(void)w;
	(void)h;
	return false;
}

static inline void ge_flush(struct drm_backend *be, struct ge_batch *batch)
{
	(void)be;
	(void)batch;
}

static inline void ge_fill(struct drm_backend *be, struct ge_batch *batch,
			   struct drm_tex *dst, unsigned int x, unsigned int y,
			   unsigned int w, unsigned int h,
			   const struct smol2d_colour *colour)
{
	(void)be;
	(void)batch;
	(void)dst;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
	(void)colour;
}

static inline void ge_blit(struct drm_backend *be, struct ge_batch *batch,
			   struct drm_tex *dst, const struct drm_tex *src,
			   unsigned int sx, unsigned int sy, unsigned int x,
			   unsigned int y, unsigned int w, unsigned int h)
{
	(void)be;
	(void)batch;
	(void)dst;
	(void)src;
	(void)sx;
	(void)sy;
	(void)x;
	(void)y;
	(void)w;
	(void)h;
}

static inline int ge_present(struct drm_backend *be, struct drm_tex *dst,
			     unsigned int which)
{
	(void)be;
	(void)dst;
	(void)which;
	return -1;
}

#endif /* SMOL2D_HAVE_GE */

/*
 * Surfaces. A dumb buffer when the engine is in use and can reach it, so the
 * engine and the CPU can both work on it; plain memory otherwise, where the
 * CPU reads as fast as it writes.
 */
static int tex_dumb(struct drm_backend *be, struct drm_tex *t)
{
	if (be->card < 0 || t->tex.w > 0xffff || t->tex.h > 0xffff)
		return -1;

	if (smoldrm_createdumbbuffer(be->card, (uint16_t)t->tex.w,
				     (uint16_t)t->tex.h, (uint8_t)(be->bpp * 8),
				     &t->buffer))
		return -1;

	if (smoldrm_mmapdumbbuffer(&t->buffer)) {
		smoldrm_cleanupdumbbuffer(&t->buffer);
		memset(&t->buffer, 0, sizeof(t->buffer));
		return -1;
	}

	t->pixels = t->buffer.mapped;
	t->stride = SMOLDRM_DUMBBUFFER_PITCH(&t->buffer);
	t->dumb = true;

	return 0;
}

static void tex_release(struct drm_backend *be, struct drm_tex *t)
{
	ge_unregister(be, t);

	if (t->dumb) {
		smoldrm_cleanupdumbbuffer(&t->buffer);
		memset(&t->buffer, 0, sizeof(t->buffer));
	} else if (t->dmabuf >= 0) {
		/* the mapping is ours; the fd stays the owner's */
		if (t->pixels)
			munmap(t->pixels, t->mapped);
	} else {
		free(t->pixels);
	}

	t->pixels = NULL;
	t->dumb = false;
	t->dmabuf = -1;
}

static void tex_reset(struct drm_tex *t, unsigned int width, unsigned int height)
{
	memset(t, 0, sizeof(*t));
	t->tex.w = width;
	t->tex.h = height;
	t->key = -1;
	t->dmabuf = -1;
}

static int tex_init(struct drm_backend *be, struct drm_tex *t,
		    unsigned int width, unsigned int height)
{
	tex_reset(t, width, height);

	if (ge_active(be) && !tex_dumb(be, t)) {
		if (ge_register(be, t))
			return 0;

		/*
		 * The engine cannot reach it, so there is no point in it being
		 * slow for the CPU to read as well.
		 */
		tex_release(be, t);
	}

	t->stride = width * be->bpp;
	t->pixels = calloc(t->stride, height);
	if (!t->pixels)
		return -1;

	return 0;
}

/* The fourcc as DRM spells it, for a message */
#define FOURCC_ARGS(_f) (char)((_f) & 0xff), (char)(((_f) >> 8) & 0xff), \
			(char)(((_f) >> 16) & 0xff), (char)(((_f) >> 24) & 0xff)

static const char *csname(enum smol2d_colourspace cs)
{
	switch (cs) {
	case SMOL2D_CS_C8:
		return "C8";
	case SMOL2D_CS_RGB565:
		return "RGB565";
	case SMOL2D_CS_ARGB8888:
		return "ARGB8888";
	case SMOL2D_CS_ARGB4444:
		return "ARGB4444";
	case SMOL2D_CS_ARGB1555:
		return "ARGB1555";
	case SMOL2D_CS_C8_EMULATED:
		return "C8 (emulated)";
	case SMOL2D_CS_C8_PACKED:
		return "C8 (packed)";
	}

	return "?";
}

static uint32_t csfourcc(enum smol2d_colourspace cs)
{
	switch (cs) {
	case SMOL2D_CS_C8:
	case SMOL2D_CS_C8_EMULATED:
	case SMOL2D_CS_C8_PACKED:
		return DRM_FORMAT_C8;
	case SMOL2D_CS_RGB565:
		return DRM_FORMAT_RGB565;
	case SMOL2D_CS_ARGB8888:
		return DRM_FORMAT_ARGB8888;
	case SMOL2D_CS_ARGB4444:
		return DRM_FORMAT_ARGB4444;
	case SMOL2D_CS_ARGB1555:
		return DRM_FORMAT_ARGB1555;
	}

	return 0;
}

/*
 * What present() can turn a session into: its own format, or RG16 for C8 with
 * the palette applied on the way, exactly as for a display that has no C8.
 * XR24 is taken for ARGB8888 too: a fill is opaque unless asked otherwise
 * and a blit carries alpha across, so what lands in the unused byte is 0xff
 * or the app's own. Returns the surface's bits a pixel, 0 for a mismatch.
 */
static uint8_t surfacebpp(enum smol2d_colourspace cs, uint32_t fourcc)
{
	switch (fourcc) {
	case DRM_FORMAT_C8:
		return cs == SMOL2D_CS_C8 ? 8 : 0;
	case DRM_FORMAT_RGB565:
		return cs == SMOL2D_CS_C8 || cs == SMOL2D_CS_RGB565 ? 16 : 0;
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		/*
		 * C8 and RGB565 here too, opaque, converted on the way out as
		 * C8 is for RG16: the layer a program is handed has an alpha
		 * channel when something below it has to show through, and that
		 * is not a reason a program drawing indexed colour - or the 16
		 * bit pixels an emulated video chip produces - cannot draw into
		 * it.
		 */
		return cs == SMOL2D_CS_ARGB8888 || cs == SMOL2D_CS_C8 ||
		       cs == SMOL2D_CS_RGB565 ? 32 : 0;
	case DRM_FORMAT_ARGB4444:
		return cs == SMOL2D_CS_ARGB4444 ? 16 : 0;
	case DRM_FORMAT_ARGB1555:
		return cs == SMOL2D_CS_ARGB1555 ? 16 : 0;
	}

	return 0;
}

/*
 * A scan-out buffer: a dumb buffer with a framebuffer on it, added by fourcc
 * since the legacy bpp and depth pair has no spelling for a 16 bit format
 * with alpha in it, and depth 24 at 32 bits would be XRGB8888, which the
 * SigmaStar GOP does not have.
 */
static int scanout_init(struct drm_backend *be, struct drm_tex *t,
			uint8_t bpp, uint32_t fourcc)
{
	struct drm_mode_fb_cmd2 fbcmd = { 0 };

	tex_reset(t, be->mode.hdisplay, be->mode.vdisplay);
	t->builtin = true;
	t->fourcc = fourcc;

	if (smoldrm_createdumbbuffer(be->card, be->mode.hdisplay,
				     be->mode.vdisplay, bpp, &t->buffer))
		return -1;

	fbcmd.width = t->buffer.dmcb.width;
	fbcmd.height = t->buffer.dmcb.height;
	fbcmd.pixel_format = fourcc;
	fbcmd.handles[0] = t->buffer.dmcb.handle;
	fbcmd.pitches[0] = t->buffer.dmcb.pitch;

	if (ioctl(be->card, DRM_IOCTL_MODE_ADDFB2, &fbcmd))
		goto err;
	t->buffer.fbid = fbcmd.fb_id;

	if (smoldrm_mmapdumbbuffer(&t->buffer))
		goto err;

	t->pixels = t->buffer.mapped;
	t->stride = SMOLDRM_DUMBBUFFER_PITCH(&t->buffer);
	t->dumb = true;

	return 0;

err:
	/*
	 * The buffer itself was very likely created before ADDFB said no, so
	 * put it back before anyone asks for another one.
	 */
	smoldrm_cleanupdumbbuffer(&t->buffer);
	memset(&t->buffer, 0, sizeof(t->buffer));
	return -1;
}

static int scanout_create(struct drm_backend *be)
{
	uint32_t fourcc = csfourcc(be->cs);
	unsigned int i;

	be->scanoutbpp = (uint8_t)(be->bpp * 8);

	if (be->cs == SMOL2D_CS_C8) {
		/*
		 * An indexed scan-out buffer if the display can have one,
		 * otherwise RGB565 and the palette applied by present(), and
		 * failing that XRGB8888 the same way. C8 is not universal: a
		 * SigmaStar GOP refuses it at ADDFB, a virtio-gpu will only
		 * make a 32bpp buffer, so the failures are fallbacks and not
		 * errors.
		 *
		 * The test is whether the display will actually *show* the
		 * buffer, not whether ADDFB took it.  A nouveau nv04 display
		 * accepts a C8 framebuffer quite happily and then refuses the
		 * modeset, because no plane on it carries the format - so a
		 * fallback that stops at ADDFB picks C8, fails the modeset
		 * several steps later, and reports nothing more useful than
		 * being unable to open a display.  Trying the modeset here
		 * costs one ioctl per candidate and is the only answer that
		 * means anything.
		 */
		static const struct {
			uint8_t bpp;
			uint32_t fourcc;
		} want[] = {
			{ 8, DRM_FORMAT_C8 },
			{ 16, DRM_FORMAT_RGB565 },
			{ 32, DRM_FORMAT_XRGB8888 },
		};
		unsigned int k = 0;

		/* emulated never takes the indexed buffer, packed only 32 bit */
		if (be->emulated)
			k = 1;
		if (be->packed)
			k = 2;

		for (; k < SMOLDRM_ARRAYSZ(want); k++) {
			if (scanout_init(be, &be->scanout[0], want[k].bpp,
					 want[k].fourcc))
				continue;

			if (!smoldrm_attachdumbbuffertocrtc(
					&be->scanout[0].buffer, be->conn_id,
					be->crtc_id, &be->mode)) {
				be->scanoutbpp = want[k].bpp;
				fourcc = want[k].fourcc;
				break;
			}

			tex_release(be, &be->scanout[0]);
		}

		if (k == SMOLDRM_ARRAYSZ(want))
			return -1;
	} else if (scanout_init(be, &be->scanout[0], be->scanoutbpp, fourcc)) {
		return -1;
	}

	be->nscanout = 1;
	for (i = 1; i < NBUFFERS; i++) {
		if (scanout_init(be, &be->scanout[i], be->scanoutbpp, fourcc))
			return -1;
		be->nscanout++;
	}

	return 0;
}

/*
 * Somebody else's surface as a scan-out buffer of ours: mapped for the CPU
 * and, when the engine is in use, registered with it by the fd. A dma-buf
 * exported from a DRM GEM buffer maps from offset 0 for its whole size.
 */
static int surface_import(struct drm_backend *be, struct drm_tex *t,
			  const struct smol2d_surface *surface)
{
	uint32_t fourcc = surface->fourcc ? surface->fourcc : csfourcc(be->cs);
	uint8_t bpp = surfacebpp(be->cs, fourcc);
	void *mapped;

	if (surface->fd < 0 || !surface->width || !surface->height) {
		printf("smol2d: no surface to draw into\n");
		return -1;
	}

	if (!bpp) {
		printf("smol2d: the surface is %c%c%c%c, which a %s session cannot be presented into\n",
		       FOURCC_ARGS(fourcc), csname(be->cs));
		return -1;
	}

	if (surface->stride < surface->width * (bpp / 8)) {
		printf("smol2d: surface stride %u is short of %u pixels at %u bits\n",
		       surface->stride, surface->width, bpp);
		return -1;
	}

	tex_reset(t, surface->width, surface->height);
	t->builtin = true;
	t->fourcc = fourcc;
	t->stride = surface->stride;
	t->mapped = (size_t)surface->stride * surface->height;

	mapped = mmap(NULL, t->mapped, PROT_READ | PROT_WRITE, MAP_SHARED,
		      surface->fd, 0);
	if (mapped == MAP_FAILED) {
		printf("smol2d: could not map fd %d, %zu bytes (%ux%u stride %u): %d\n",
		       surface->fd, t->mapped, surface->width, surface->height,
		       surface->stride, errno);
		return -1;
	}

	t->pixels = mapped;
	t->dmabuf = surface->fd;
	be->scanoutbpp = bpp;

	return 0;
}

/*
 * Bracket a CPU write into somebody else's surface. An imported dma-buf is
 * mapped cached, and the display reads DRAM: without this the pixels sit in
 * the cache, the program reads them back and sees them, and the panel keeps
 * showing what was there before. The engine never has this problem - it is
 * a device writing DRAM - which is exactly why it goes unnoticed until the
 * engine is not there. A dumb buffer of our own is write-combining and needs
 * nothing. The ioctl is a cache hint and not permission: an exporter without
 * it is carried on from.
 */
static void surface_sync(const struct drm_tex *t, uint64_t flags)
{
	struct dma_buf_sync sync = { .flags = flags };

	if (t->dmabuf < 0)
		return;

	ioctl(t->dmabuf, DMA_BUF_IOCTL_SYNC, &sync);
}

/*
 * THE SEAT
 *
 * smolutils gives a logged in session a "seat": a directory of the device
 * nodes that session may use, owned by whoever logged in. The nodes under /dev
 * belong to root, so for anybody who is not root the seat is the only way to a
 * card or a keyboard - and not being root is the normal case for something a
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
	if (n < 0 || (size_t)n >= len)
		return NULL;

	if (access(buf, R_OK | W_OK))
		return NULL;

	return buf;
}

/*
 * Which card to draw on: what SMOL2D_DRM_CARD says, else this session's seat,
 * else nothing - and nothing means the caller's own default, which is right
 * for a machine with no seats.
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
 * it over /dev/input, which a seated session cannot open - so do the walk over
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

	if (be->haskeyboard)
		printf("smol2d: reading keys from %s\n", be->keyboard.name);
}

static void backend_destroy(struct drm_backend *be)
{
	unsigned int i;

	if (be->haskeyboard)
		smolinput_close(&be->keyboard);

	ge_close(be);
	tex_release(be, &be->backbuffer);
	for (i = 0; i < be->nscanout; i++)
		tex_release(be, &be->scanout[i]);

	if (be->card >= 0) {
		if (be->owned)
			smoldrm_close(be->card);
		else
			close(be->card);
	}

	free(be);
}

static struct drm_backend *backend_new(enum smol2d_colourspace cs)
{
	struct drm_backend *be;
	unsigned int i;

	if (!smol2d_cs_bpp(cs))
		return NULL;

	/*
	 * SMOL2D_C8=emulated|packed: what a plain C8 request becomes. For a
	 * program that asks for C8 and knows nothing else, on a display that
	 * has no C8 or behind a host that expands the packed frame itself --
	 * chosen by whoever starts the program, since only they know what is
	 * at the other end.
	 */
	if (cs == SMOL2D_CS_C8) {
		const char *want = getenv("SMOL2D_C8");

		if (want && !strcmp(want, "emulated"))
			cs = SMOL2D_CS_C8_EMULATED;
		else if (want && !strcmp(want, "packed"))
			cs = SMOL2D_CS_C8_PACKED;
	}

	be = calloc(1, sizeof(*be));
	if (!be)
		return NULL;

	be->packed = cs == SMOL2D_CS_C8_PACKED;
	be->emulated = cs == SMOL2D_CS_C8_EMULATED || be->packed;
	be->scale = 1;
	if (be->emulated)
		cs = SMOL2D_CS_C8;

	be->card = -1;
	be->cs = cs;
	be->bpp = smol2d_cs_bpp(cs);
	be->start = now_ns();
	be->backbuffer.dmabuf = -1;
#ifdef SMOL2D_HAVE_GE
	be->ge.fd = -1;
#endif

	/*
	 * Until the first smol2d_setpalette() an indexed frame put through the
	 * lookup tables would come out black and look broken rather than empty,
	 * so start on a grey ramp - which is what a CLUT nobody has written
	 * looks like too.
	 */
	for (i = 0; i < 256; i++) {
		be->lut16[i] = smol2d_rgb565((uint8_t)i, (uint8_t)i, (uint8_t)i);
		be->lut32[i] = smol2d_argb8888(0xff, (uint8_t)i, (uint8_t)i,
					       (uint8_t)i);
	}

	return be;
}

/* What the two ways in share once the scan-out buffers exist */
static int backend_finish(struct drm_backend *be, void **backend_cntx)
{
	const char *noge;

	/*
	 * Which way round the frame goes out. The environment is the way to
	 * answer that for a device whose panel is upside down without every app
	 * having to know, and smol2d_setrotation() overrides it.
	 */
	if (getenv("SMOL2D_ROTATE"))
		be->rot180 = atoi(getenv("SMOL2D_ROTATE")) == 180;

	/*
	 * The engine, if there is one for this session, has to be open before
	 * the backbuffer exists so the backbuffer can be made somewhere it can
	 * reach. If it cannot reach the backbuffer there is nothing for it to
	 * do - every fill, blit and present ends up there - so that is the
	 * software path too, and the backbuffer goes back to plain memory.
	 */
	/*
	 * The packed frame's host also scales: on a mode of at least 640x400
	 * the backbuffer is half the mode each way and the host doubles it, so
	 * the guest moves a quarter of the pixels.
	 */
	if (be->packed && be->mode.hdisplay >= 640 && be->mode.vdisplay >= 400)
		be->scale = 2;

	noge = ge_open(be);
	if (tex_init(be, &be->backbuffer, be->mode.hdisplay / be->scale,
		     be->mode.vdisplay / be->scale))
		return -1;
#ifdef SMOL2D_HAVE_GE
	if (be->hasge && !be->backbuffer.ge.handle) {
		tex_release(be, &be->backbuffer);
		ge_close(be);
		noge = "backbuffer is out of the GE's reach";
		if (tex_init(be, &be->backbuffer, be->mode.hdisplay / be->scale,
			     be->mode.vdisplay / be->scale))
			return -1;
	}
#endif
	be->backbuffer.builtin = true;

	/* none of the scan-out buffers has anything of ours in it yet */
	damage_all(be);

	openkeyboard(be);

	if (noge)
		printf("smol2d: drawing in software (%s)\n", noge);
	else
		printf("smol2d: drawing with the GE\n");

	*backend_cntx = be;
	return 0;
}

static int init_owned(void **backend_cntx, enum smol2d_colourspace cs)
{
	struct drm_mode_card_res __smoldrm_cleanup_resources res = { 0 };
	char cardpath[SMOL2D_SEAT_PATH_MAX];
	struct drm_backend *be;

	be = backend_new(cs);
	if (!be)
		return -1;

	/*
	 * Say which step failed.  "could not open a display" on its own sends
	 * the reader looking at their own program, and every one of these is
	 * a different thing to go and check: a card nobody else is already
	 * mastering, an output with a monitor on it, a format the hardware
	 * will scan out, a modeset the driver will accept.
	 */

	/* nothing from findcard() is smoldrm's own default */
	be->card = smoldrm_open(findcard(cardpath, sizeof(cardpath)));
	if (be->card < 0) {
		printf("smol2d: cannot open the card, or something else is "
		       "drm master\n");
		goto err;
	}
	be->owned = true;

	if (smoldrm_getresources(be->card, &res)) {
		printf("smol2d: the card will not say what it has\n");
		goto err;
	}

	if (findoutput(be->card, &res, &be->conn_id, &be->crtc_id, &be->mode)) {
		printf("smol2d: no connected output with a usable mode\n");
		goto err;
	}

	if (scanout_create(be)) {
		printf("smol2d: no scan-out buffer this display will take "
		       "for a %u bit session\n", smol2d_cs_bpp(be->cs) * 8);
		goto err;
	}

	if (smoldrm_attachdumbbuffertocrtc(&be->scanout[0].buffer, be->conn_id,
					   be->crtc_id, &be->mode)) {
		printf("smol2d: the modeset was refused (%ux%u on crtc %u)\n",
		       be->mode.hdisplay, be->mode.vdisplay, be->crtc_id);
		goto err;
	}

	be->back = 1;
	be->front = 0;

	/*
	 * Knobs for working out where a present goes on hardware that cannot be
	 * watched any other way. Waiting for the vblank and flipping are the
	 * two things it does besides the copy, and each can be turned off on
	 * its own, so the difference says which one costs.
	 */
	be->noflip = getenv("SMOL2D_DRM_NOFLIP") != NULL;
	be->novblank = getenv("SMOL2D_DRM_NOVBLANK") != NULL;
	be->verbose = getenv("SMOL2D_DRM_VERBOSE") != NULL;
	if (be->noflip)
		be->back = be->front;

	printf("smol2d: owning the display, %ux%u\n", be->mode.hdisplay,
	       be->mode.vdisplay);
	if (be->verbose)
		printf("smol2d: %uHz, %u buffers, flipping %s, vblank wait %s\n",
		       be->mode.vrefresh, be->nscanout,
		       be->noflip ? "off" : "on", be->novblank ? "off" : "on");

	if (backend_finish(be, backend_cntx))
		goto err;

	return 0;

err:
	backend_destroy(be);
	return -1;
}

int smol2d_init_surfaces(void **backend_cntx, enum smol2d_colourspace cs,
			 const struct smol2d_surface *surfaces,
			 unsigned int nsurfaces)
{
	char cardpath[SMOL2D_SEAT_PATH_MAX];
	struct drm_backend *be;
	const char *card;

	if (!backend_cntx || !surfaces || !nsurfaces || nsurfaces > NBUFFERS)
		return -1;

	be = backend_new(cs);
	if (!be)
		return -1;

	/*
	 * The card is for allocating the backbuffer and textures as dumb
	 * buffers the engine can reach, which takes no mastering - only
	 * modesetting does, and that is the owner's. Without the card the
	 * surfaces are plain memory and the engine, which cannot reach plain
	 * memory, stays out of it: the usual software fallback.
	 */
	card = findcard(cardpath, sizeof(cardpath));
	be->card = open(card ? card : "/dev/dri/card0", O_RDWR | O_CLOEXEC);

	for (be->nscanout = 0; be->nscanout < nsurfaces; be->nscanout++)
		if (surface_import(be, &be->scanout[be->nscanout],
				   &surfaces[be->nscanout]))
			goto err;

	be->back = 0;

	if (nsurfaces > 1) {
		ring_open(be);

		/*
		 * And if there is no way to say which buffer is finished, use
		 * one of them and nothing else. Drawing round a ring nobody
		 * flips puts two frames in three into memory that is not being
		 * scanned out, which looks like the program has hung; before
		 * the ring existed the same program drew into the one buffer it
		 * was given and worked. A consumer built without the bus, or an
		 * owner that handed over a ring and no topic, gets that back.
		 */
		if (!ring_live(be)) {
			printf("smol2d: no way to say a frame is finished, so using one buffer of %u\n",
			       nsurfaces);
			be->nscanout = 1;
		}
	}

	/* the frame is the surface's size; mode is only ever read for that */
	be->mode.hdisplay = (uint16_t)surfaces[0].width;
	be->mode.vdisplay = (uint16_t)surfaces[0].height;

	printf("smol2d: drawing into %u %ux%u %c%c%c%c surface%s somebody else is scanning out%s\n",
	       nsurfaces, surfaces[0].width, surfaces[0].height,
	       FOURCC_ARGS(surfaces[0].fourcc ? surfaces[0].fourcc : csfourcc(cs)),
	       nsurfaces == 1 ? "" : "s",
	       nsurfaces == 1 ? " (no ring, so frames will tear)" : "");

	if (backend_finish(be, backend_cntx))
		goto err;

	return 0;

err:
	backend_destroy(be);
	return -1;
}

/* <w>x<h>:<fourcc>:<stride>, as in 640x480:RG16:1280 */
static int parsesurface(const char *spec, struct smol2d_surface *surface)
{
	char *end;

	surface->width = (unsigned int)strtoul(spec, &end, 10);
	if (end == spec || *end != 'x')
		return -1;
	spec = end + 1;

	surface->height = (unsigned int)strtoul(spec, &end, 10);
	if (end == spec || *end != ':')
		return -1;
	spec = end + 1;

	if (!spec[0] || !spec[1] || !spec[2] || !spec[3] || spec[4] != ':')
		return -1;
	surface->fourcc = fourcc_code(spec[0], spec[1], spec[2], spec[3]);
	spec += 5;

	surface->stride = (unsigned int)strtoul(spec, &end, 10);
	if (end == spec || *end)
		return -1;

	return surface->width && surface->height && surface->stride ? 0 : -1;
}

int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs)
{
	const char *fds = getenv("SMOL2D_SURFACE_FDS");
	const char *fd = getenv("SMOL2D_SURFACE_FD");
	const char *spec = getenv("SMOL2D_SURFACE");
	struct smol2d_surface surfaces[NBUFFERS];
	unsigned int n = 0;
	char *end;

	if (!backend_cntx)
		return -1;

	if (!fd && !fds && !spec)
		return init_owned(backend_cntx, cs);

	/* one without the other is a mistake worth hearing about */
	if ((!fd && !fds) || !spec || parsesurface(spec, &surfaces[0])) {
		printf("smol2d: SMOL2D_SURFACE_FD=<fd> and SMOL2D_SURFACE=<w>x<h>:<fourcc>:<stride> go together\n");
		return -1;
	}

	/*
	 * A list of fds is a ring of buffers that all look the same, so the one
	 * geometry describes all of them; a single fd is the old handover, which
	 * still works and still tears.
	 */
	if (fds) {
		const char *at = fds;

		while (*at && n < NBUFFERS) {
			long v = strtol(at, &end, 10);

			if (end == at || v < 0) {
				printf("smol2d: SMOL2D_SURFACE_FDS is not a list of fds: %s\n",
				       fds);
				return -1;
			}

			surfaces[n] = surfaces[0];
			surfaces[n].fd = (int) v;
			n++;

			at = *end == ',' ? end + 1 : end;
		}

		if (!n) {
			printf("smol2d: SMOL2D_SURFACE_FDS is empty\n");
			return -1;
		}
	} else {
		surfaces[0].fd = (int) strtol(fd, &end, 10);
		if (end == fd || *end || surfaces[0].fd < 0) {
			printf("smol2d: SMOL2D_SURFACE_FD is not an fd: %s\n", fd);
			return -1;
		}
		n = 1;
	}

	return smol2d_init_surfaces(backend_cntx, cs, surfaces, n);
}

int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette)
{
	struct drm_backend *be = backend_cntx;
	struct smoldrm_clut clut;
	unsigned int i;

	if (!be || !palette)
		return -1;

	/* nothing in a true colour frame is looked up */
	if (be->cs != SMOL2D_CS_C8)
		return 0;

	for (i = 0; i < SMOLDRM_CLUT_SIZE; i++) {
		const struct smol2d_colour_chunky *c = &palette->colours[i];

		smoldrm_clut_setentry(&clut, (uint8_t)i, c->r, c->g, c->b);
		be->lut16[i] = smol2d_rgb565(c->r, c->g, c->b);
		be->lut32[i] = smol2d_argb8888(0xff, c->r, c->g, c->b);
	}

	/*
	 * With a true colour scan-out buffer the palette is ours to apply in
	 * present(), so it is baked into every buffer and they all have to be
	 * done again - which is why a game that flashes the palette is the
	 * expensive case here and free on real C8. The CRTC's CLUT is then a
	 * gamma ramp over finished colours - loading the palette into it would
	 * mangle them, so it is left alone.
	 */
	if (be->scanoutbpp != 8) {
		damage_all(be);
		return 0;
	}

	/* a C8 surface of somebody else's has a CLUT that is theirs to load */
	if (!be->owned)
		return 0;

	return smoldrm_setclut(be->card, be->crtc_id, &clut) ? -1 : 0;
}

int smol2d_setrotation(void *backend_cntx, unsigned int degrees)
{
	struct drm_backend *be = backend_cntx;

	if (!be)
		return -1;

	switch (degrees) {
	case 0:
		be->rot180 = false;
		break;
	case 180:
		be->rot180 = true;
		break;
	default:
		return -1;
	}

	/* every buffer is now the wrong way round */
	damage_all(be);

	return 0;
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
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex;

	if (!be || !tex || !width || !height)
		return -1;

	drmtex = calloc(1, sizeof(*drmtex));
	if (!drmtex)
		return -1;

	if (tex_init(be, drmtex, width, height)) {
		free(drmtex);
		return -1;
	}

	*tex = &drmtex->tex;
	return 0;
}

void smol2d_tex_destroy(void *backend_cntx, struct smol2d_tex *tex)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	if (!be || !drmtex || drmtex->builtin)
		return;

	tex_release(be, drmtex);
	free(drmtex);
}

int smol2d_tex_load(void *backend_cntx, struct smol2d_tex *tex, const uint8_t *pixels)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	if (!be || !drmtex || !pixels)
		return -1;

	smol2d_px_copy(drmtex->pixels, drmtex->stride, pixels,
		       drmtex->tex.w * be->bpp, drmtex->tex.w, drmtex->tex.h,
		       be->bpp);
	damaged(be, tex, 0, 0, drmtex->tex.w, drmtex->tex.h);

	return 0;
}

uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride)
{
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	(void)backend_cntx;

	if (!drmtex || !stride)
		return NULL;

	*stride = drmtex->stride;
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
	struct ge_batch batch = { .n = 0 };
	uint32_t pixel;
	int x = 0, y = 0;
	unsigned int w, h;

	if (!be || !drmtex || !colour)
		return -1;

	pixel = smol2d_colour_pixel(be->cs, colour);
	w = drmtex->tex.w;
	h = drmtex->tex.h;

	/* the whole of a byte a pixel surface is one memset */
	if (!be->hasclip && !be->mask && be->bpp == 1 &&
	    drmtex->stride == drmtex->tex.w) {
		smol2d_c8_set(drmtex->pixels, (uint8_t)pixel, w * h);
		damaged(be, tex, 0, 0, w, h);
		return 0;
	}

	if (be->hasclip) {
		x = be->clip.x;
		y = be->clip.y;
		w = be->clip.w;
		h = be->clip.h;
		if (!smol2d_rect_clip(&x, &y, &w, &h, drmtex->tex.w, drmtex->tex.h))
			return 0;
	}

	/* what the mask lets through is somewhere in here */
	damaged(be, tex, x, y, w, h);

	/* the engine has no mask; a masked clear is the CPU's */
	if (!be->mask && ge_usable(be, NULL, drmtex, w, h)) {
		ge_fill(be, &batch, drmtex, (unsigned int)x, (unsigned int)y, w, h,
			colour);
		ge_flush(be, &batch);
		return 0;
	}

	sw_fill(be, drmtex, x, y, w, h, pixel, be->mask);

	return 0;
}

int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	if (!be || !drmtex)
		return -1;

	/* a key is a pixel, and a pixel has only so many bits */
	if (key >= 0 && be->bpp < 4 && (unsigned int)key >> (be->bpp * 8))
		return -1;

	drmtex->key = key < 0 ? -1 : key;

	return 0;
}

int smol2d_tex_renderto(void *backend_cntx, struct smol2d_tex *tex, struct smol2d_drawlist *drawlist)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;
	struct ge_batch batch = { .n = 0 };
	unsigned int i;

	if (!be || !drmtex || !drawlist)
		return -1;

	for (i = 0; i < drawlist->nsprites; i++) {
		const struct smol2d_sprite *sprite = drawlist->sprites[i];
		const struct drm_tex *src;
		struct smol2d_rect from;
		int x, y;
		unsigned int w, h;

		if (!sprite || !sprite->tex)
			continue;

		src = (const struct drm_tex *)sprite->tex;

		if (resolvefrom(&from, &sprite->from, src->tex.w, src->tex.h))
			continue;

		/* the part of it that lands, which is also the damage */
		x = sprite->x;
		y = sprite->y;
		w = from.w;
		h = from.h;
		if (!smol2d_rect_clip(&x, &y, &w, &h, drmtex->tex.w, drmtex->tex.h))
			continue;

		damaged(be, tex, x, y, w, h);

		if (!sprite->flip && ge_reaches(be, src, drmtex)) {
			ge_blit(be, &batch, drmtex, src,
				(unsigned int)(from.x + (x - sprite->x)),
				(unsigned int)(from.y + (y - sprite->y)),
				(unsigned int)x, (unsigned int)y, w, h);
			continue;
		}

		ge_flush(be, &batch);
		sw_blit(be, drmtex, src, &from, sprite->x, sprite->y, src->key,
			sprite->flip, SMOL2D_ROP_COPY, NULL);
	}

	ge_flush(be, &batch);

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
	struct smolinput_key got = { 0 };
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

	ret = smolinput_waitkey(&be->keyboard, &got, (int)timeout);
	if (ret <= 0)
		return ret;

	/* only a press counts; letting go of the key that got here does not */
	return got.state == SMOLINPUT_PRESSED;
}

/*
 * Events: the keyboard's keys with their codes, and what each says (with
 * Shift if it is held). No pointer here yet, no resizing a mode that is
 * the display's, and no sound until smolalsa is in.
 */
int smol2d_getevent(void *backend_cntx, struct smol2d_event *event)
{
	struct drm_backend *be = backend_cntx;
	struct smolinput_key got = { 0 };
	int ret, shift;

	if (!be || !event)
		return -1;
	if (!be->haskeyboard)
		return 0;
	ret = smolinput_readkey(&be->keyboard, &got);
	if (ret <= 0)
		return ret;
	shift = smolinput_isdown(&be->keyboard, KEY_LEFTSHIFT) ||
		smolinput_isdown(&be->keyboard, KEY_RIGHTSHIFT);
	memset(event, 0, sizeof(*event));
	event->type = SMOL2D_EV_KEY;
	event->code = got.code;
	event->keysym = smol2d_code_keysym(got.code, shift);
	event->down = got.state != SMOLINPUT_RELEASED;
	return 1;
}

int smol2d_poll(void *backend_cntx, unsigned int timeout_ms)
{
	struct drm_backend *be = backend_cntx;
	struct pollfd p;

	if (!be)
		return -1;
	if (!be->haskeyboard) {
		if (timeout_ms)
			poll(NULL, 0, (int)timeout_ms);
		return 0;
	}
	p.fd = be->keyboard.fd;
	p.events = POLLIN;
	p.revents = 0;
	return poll(&p, 1, (int)timeout_ms) > 0;
}

int smol2d_resize(void *backend_cntx, unsigned int w, unsigned int h)
{
	(void)backend_cntx;
	(void)w;
	(void)h;
	return -1;
}

int smol2d_pointer(void *backend_cntx, int relative, int hide_cursor)
{
	(void)backend_cntx;
	(void)relative;
	(void)hide_cursor;
	return -1;
}

int smol2d_audio_open(void *backend_cntx, double rate)
{
	(void)backend_cntx;
	(void)rate;
	return -1;
}

int smol2d_audio_write(void *backend_cntx, const int16_t *lr, size_t frames)
{
	(void)backend_cntx;
	(void)lr;
	(void)frames;
	return -1;
}

void smol2d_audio_gap(void *backend_cntx)
{
	(void)backend_cntx;
}

int smol2d_audio_stats(void *backend_cntx, double *fill_ms)
{
	(void)backend_cntx;
	(void)fill_ms;
	return -1;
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
 * A made ready pipeline. The op list is copied in and what the backend can
 * settle in advance is settled here: which surface each op draws into, and for
 * a blit which surface it reads and which part of it. Running it does none of
 * that again, so a frame costs the dynamic fields the caller wrote and the
 * paint itself.
 */
struct pipeline_op {
	struct drm_tex *dst;
	const struct drm_tex *src;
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
		struct drm_tex *dst = (struct drm_tex *)ops[i].dst;
		const struct drm_tex *src = (const struct drm_tex *)ops[i].blit.src;

		if (!dst)
			goto err;

		p->ready[i].dst = dst;

		switch (ops[i].type) {
		case SMOL2D_OP_FILL:
			break;
		case SMOL2D_OP_BLIT:
			if (!src || resolvefrom(&p->ready[i].from, &ops[i].blit.from,
						src->tex.w, src->tex.h))
				goto err;
			p->ready[i].src = src;
			break;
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
	struct ge_batch batch = { .n = 0 };
	unsigned int i;

	if (!be || !pipeline)
		return -1;

	for (i = 0; i < pipeline->nops; i++) {
		const struct smol2d_op *op = &pipeline->ops[i];
		const struct pipeline_op *ready = &pipeline->ready[i];
		struct drm_tex *dst = ready->dst;
		int x, y;
		unsigned int w, h;

		if (op->type == SMOL2D_OP_FILL) {
			x = op->fill.rect.x;
			y = op->fill.rect.y;
			w = op->fill.rect.w;
			h = op->fill.rect.h;
		} else {
			x = op->blit.x;
			y = op->blit.y;
			w = ready->from.w;
			h = ready->from.h;
		}

		if (!w || !h)
			continue;

		if (!smol2d_rect_clip(&x, &y, &w, &h, dst->tex.w, dst->tex.h))
			continue;

		/* what the mask or the key let through is somewhere in here */
		damaged(be, op->dst, x, y, w, h);

		if (op->type == SMOL2D_OP_FILL) {
			/* the engine has no mask; a masked fill is the CPU's */
			if (!op->mask && ge_usable(be, NULL, dst, w, h)) {
				ge_fill(be, &batch, dst, (unsigned int)x,
					(unsigned int)y, w, h, &op->fill.colour);
				continue;
			}

			ge_flush(be, &batch);
			sw_fill(be, dst, x, y, w, h,
				smol2d_colour_pixel(be->cs, &op->fill.colour),
				op->mask);
			continue;
		}

		/* and a copy straight on is all it does of a blit */
		if (!op->mask && !op->blit.flip && op->rop == SMOL2D_ROP_COPY &&
		    ge_reaches(be, ready->src, dst)) {
			ge_blit(be, &batch, dst, ready->src,
				(unsigned int)(ready->from.x + (x - op->blit.x)),
				(unsigned int)(ready->from.y + (y - op->blit.y)),
				(unsigned int)x, (unsigned int)y, w, h);
			continue;
		}

		ge_flush(be, &batch);
		sw_blit(be, dst, ready->src, &ready->from, op->blit.x, op->blit.y,
			ready->src->key, op->blit.flip, op->rop, op->mask);
	}

	ge_flush(be, &batch);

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

#ifdef SMOL2D_HAVE_SMOLBUS
static int ring_live(struct drm_backend *be)
{
	return be->onbus && be->showtopic;
}

/*
 * The display's owner answering with the buffer it has just put on the panel.
 * That is the only way to know a buffer is off the screen and safe to draw into
 * again; the alternative is guessing at the latency of a flip, and a guess that
 * is one frame out puts half of an old frame on the screen.
 */
static void ring_panel(struct smolbus *bus, const struct smolbus_message *msg,
		       void *priv)
{
	struct drm_backend *be = priv;
	uint32_t index;

	(void) bus;

	if (msg->lapped || !msg->payload || msg->bytes < sizeof(index))
		return;

	memcpy(&index, msg->payload, sizeof(index));

	if (index < be->nscanout) {
		be->onpanel = index;
		be->haveonpanel = true;
	}
}

/*
 * Join the bus and take the two topics the owner named. Both have to already
 * exist - the owner creates them before it starts anything, because their
 * geometry is its business and because a late subscriber would mean the first
 * frame is dropped.
 *
 * Failing here is not fatal. Without the handshake there is still a ring, and
 * drawing round it is still better than drawing into one buffer; what is lost
 * is the guarantee that the buffer being drawn into is not the one on the
 * panel.
 */
static void ring_open(struct drm_backend *be)
{
	const char *show = getenv("SMOL2D_SURFACE_SHOW");
	const char *panel = getenv("SMOL2D_SURFACE_PANEL");

	if (!show) {
		printf("smol2d: a ring but no SMOL2D_SURFACE_SHOW, so nothing will flip\n");
		return;
	}

	if (smolbus_connect(&be->bus, SMOLBUS_SOCKET, "smol2d")) {
		printf("smol2d: no bus, so nothing will flip\n");
		return;
	}

	if (smolbus_topic_path(&be->bus, show, NULL, &be->showtopic)) {
		printf("smol2d: no topic %s, so nothing will flip\n", show);
		smolbus_close(&be->bus);
		return;
	}

	if (panel &&
	    !smolbus_topic_path(&be->bus, panel, NULL, &be->paneltopic) &&
	    smolbus_subscribe(&be->bus, be->paneltopic, false))
		be->paneltopic = 0;

	be->onbus = true;

	printf("smol2d: saying which buffer is finished on %s%s\n", show,
	       be->paneltopic ? "" : " (and not hearing back, so no waiting)");
}

/*
 * Do not draw into what the panel is reading. With three buffers and an owner
 * that keeps up this never waits: by the time the ring comes back round to a
 * buffer, two flips have happened since it was shown. It waits when the owner
 * has fallen behind, which is the case this exists for - without it the ring
 * laps the panel and the tearing comes back under load, where it is least
 * welcome and hardest to explain.
 */
static void ring_wait(struct drm_backend *be, unsigned int next)
{
	unsigned int tries;

	if (!be->onbus || !be->paneltopic)
		return;

	for (tries = 0; tries < 100; tries++) {
		smolbus_poll(&be->bus, ring_panel, be, 0);

		if (!be->haveonpanel || be->onpanel != next)
			return;

		be->waited++;
		usleep(500);
	}
}

/* And say which one is finished, so the owner flips to it. */
static void ring_show(struct drm_backend *be, unsigned int index)
{
	uint32_t i = index;
	if (!be->onbus)
		return;

	if (smolbus_publish(&be->bus, be->showtopic, &i, sizeof(i), 0) &&
	    !be->failedshow++)
		printf("smol2d: could not say which buffer is finished\n");
}
#else
static void ring_open(struct drm_backend *be) { (void) be; }
static int ring_live(struct drm_backend *be) { (void) be; return 0; }
static void ring_wait(struct drm_backend *be, unsigned int next)
{
	(void) be;
	(void) next;
}
static void ring_show(struct drm_backend *be, unsigned int index)
{
	(void) be;
	(void) index;
}
#endif

#ifdef SMOL2D_HAVE_VEU
/*
 * Everything the engine needs before it can be used: itself, somewhere to put
 * the palette-expanded frame where it can read it, and where each scan-out
 * buffer is in memory, which only the kernel knows.  Any of those missing and
 * this is a software stretch instead, which still works.
 *
 * Measured on an SH7724 at 500 MHz, 400x240 into 800x480:
 *
 *	VEU				22.8 ms
 *	CPU, palette and stretch fused	 5.3 ms
 *	the writes alone, no reads	 2.8 ms
 *
 * So the engine is four times slower than the processor at its own speciality
 * - it moves about 42 MB/s where the CPU writes 278 - and no filter mode,
 * ratio or transform setting changes that.  Running the two together on
 * different halves of the frame is no better either: the best split is some
 * 90 rows of 480, worth a millisecond of a 23 ms frame on paper and nothing
 * at all once both engines are contending for the same SDRAM.  That is why
 * this is off unless SMOL2D_VEU is set: it is here because it leaves the
 * processor free, not because it is quick.
 */
static void veu_setup(struct drm_backend *be)
{
	size_t need = (size_t)be->backbuffer.tex.w * be->backbuffer.tex.h * 2;
	unsigned int i;

	if (!getenv("SMOL2D_VEU"))
		return;

	be->veu = veu_open();
	if (!be->veu)
		return;

	be->stage = veu_staging(be->veu, need, &be->stage_phys);
	if (!be->stage)
		goto give_up;

	for (i = 0; i < be->nscanout; i++) {
		be->scanout_phys[i] = veu_fb_phys(0, be->scanout[i].buffer.fbid);
		if (!be->scanout_phys[i])
			goto give_up;
	}

	return;
give_up:
	veu_close(be->veu);
	be->veu = NULL;
}

static void veu_teardown(struct drm_backend *be)
{
	if (be->veu) {
		veu_close(be->veu);
		be->veu = NULL;
	}
}
#else
static void veu_setup(struct drm_backend *be) { (void) be; }
static void veu_teardown(struct drm_backend *be) { (void) be; }
#endif

/*
 * Whoever owns the display is the only one that can flip it.  Owning it here
 * means asking for the flip; being handed a ring means saying which buffer is
 * finished and letting the owner flip on the blank, which comes to the same
 * thing a process away.  Being handed a single buffer means neither, and the
 * frame is on the panel as soon as it is written - in pieces, if anything is
 * moving.
 *
 * A page flip already takes effect on the next blank, so waiting for one
 * before asking costs a whole refresh: the flip goes in just after a blank and
 * lands on the one after that.  Every frame then takes two refreshes however
 * fast it was drawn, and the rate quantises to half the panel's.  Ask first,
 * and wait only when the last flip has not landed yet, which is the one case
 * there is something to wait for.
 */
static void nomoreflipping(struct drm_backend *be)
{
	be->noflip = true;
	be->back = be->front;

	printf("smol2d: this driver will not page flip, so drawing straight into\n"
	       "smol2d: the buffer on screen from now on. Expect tearing, not a\n"
	       "smol2d: modeset a frame.\n");
}

/*
 * The previous flip's completion event. Until it has come, the buffer that
 * flip replaced may still be on the display (or, on a display that is a
 * window on another machine, still be read by it), and that is the buffer the
 * next frame goes into: so present waits here BEFORE copying the frame in,
 * not only before the next flip. The frame itself was drawn in the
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

/* A flip that says when it has landed (flip_wait() reads it) */
static int pageflip(struct drm_backend *be, uint32_t fbid)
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

static int flip_to(struct drm_backend *be, unsigned int index)
{
	struct drm_tex *out = &be->scanout[index];

	if (!be->owned) {
		if (be->nscanout > 1)
			ring_show(be, index);
		return 0;
	}

	/* the frame went into the buffer on the panel; there is nothing to do */
	if (be->noflip)
		return 0;

	if (pageflip(be, out->buffer.fbid)) {
		if (!be->novblank)
			smoldrm_waitforvblank(be->card);

		if (pageflip(be, out->buffer.fbid)) {
			/*
			 * Refused twice over: this driver does not flip. Put the
			 * frame up with a modeset this once, so it is not lost,
			 * and draw into that buffer from here on.
			 */
			if (smoldrm_attachdumbbuffertocrtc(&out->buffer,
							   be->conn_id,
							   be->crtc_id, &be->mode))
				return -1;

			be->front = index;
			nomoreflipping(be);
			return 0;
		}
	}

	be->front = index;
	return 0;
}

/*
 * A frame smaller than the display, stretched on the way out: nearest
 * neighbour, the palette applied in the same pass, into the scan-out buffer
 * the panel is not reading. The whole frame every time: a stretched rectangle
 * does not land on whole pixels, and the pass is the one a software renderer
 * asked for to make everything else cheap.
 */
static int present_scaled(struct drm_backend *be, struct drm_tex *out,
			  const struct drm_tex *frame)
{
	unsigned int sw = frame->tex.w, sh = frame->tex.h;
	unsigned int dw = out->tex.w, dh = out->tex.h;

#ifdef SMOL2D_HAVE_VEU
	/*
	 * The engine stretches the whole frame: expand the palette into the
	 * staging buffer it can read, point it at the scan-out page the panel
	 * is not showing, and wait.  The CPU does nothing in between on
	 * purpose - see the note above veu_setup() for why sharing the work
	 * does not pay.
	 */
	if (be->veu && be->cs == SMOL2D_CS_C8) {
		smol2d_c8_copy_lut16(be->stage, sw * 2, frame->pixels, sw, sh,
				     be->lut16, false);

		if (!veu_start(be->veu, be->stage_phys, sw, sh, sw * 2,
			       be->scanout_phys[be->back], dw, dh,
			       out->stride, dh)) {
			veu_wait(be->veu);
			return 0;
		}

		/* it has stopped answering: finish this frame on the CPU */
		veu_teardown(be);
	}
#endif

	surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
	if (be->cs == SMOL2D_CS_C8)
		smol2d_c8_scale_lut16(out->pixels, out->stride, dw, dh,
				      frame->pixels, sw, sh, be->lut16);
	else
		smol2d_px_scale16(out->pixels, out->stride, dw, dh,
				  frame->pixels, frame->stride, sw, sh);
	surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

	return 0;
}

int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	struct drm_backend *be = backend_cntx;

	if (!be || !w || !h)
		return -1;

	/* only ever smaller, and only the cases the stretch is written for:
	 * an indexed session, where the palette is applied on the way, or any
	 * 16bpp true colour one, where it is a plain nearest-neighbour blow
	 * up.  Both need a 16bpp scan-out buffer to land in. */
	if (w > be->mode.hdisplay || h > be->mode.vdisplay)
		return -1;
	if (be->scanoutbpp != 16)
		return -1;
	if (be->cs != SMOL2D_CS_C8 && smol2d_cs_bpp(be->cs) != 2)
		return -1;

	if (w == be->mode.hdisplay && h == be->mode.vdisplay) {
		veu_teardown(be);
		be->scaling = false;
		return 0;
	}

	tex_release(be, &be->backbuffer);
	if (tex_init(be, &be->backbuffer, w, h)) {
		/* leave the caller with the backbuffer it had */
		if (!tex_init(be, &be->backbuffer, be->mode.hdisplay,
			      be->mode.vdisplay))
			be->backbuffer.builtin = true;
		return -1;
	}
	be->backbuffer.builtin = true;
	be->scaling = true;
	damage_all(be);

	veu_setup(be);

	printf("smol2d: %ux%u stretched to %ux%u by %s\n", w, h,
	       be->mode.hdisplay, be->mode.vdisplay,
#ifdef SMOL2D_HAVE_VEU
	       be->veu ? "the VEU" : "the CPU");
#else
	       "the CPU");
#endif

	return 0;
}

/* The whole frame onto a scan-out buffer, turned round if it is to be */
static void present_whole(struct drm_backend *be, struct drm_tex *out,
			  const struct drm_tex *frame)
{
	if (be->cs == SMOL2D_CS_C8) {
		surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

		if (be->scanoutbpp == 8 && !be->rot180)
			smol2d_c8_copy(out->pixels, out->stride, frame->pixels,
				       frame->tex.w, frame->tex.h);
		else if (be->scanoutbpp == 8)
			smol2d_c8_copy_rot180(out->pixels, out->stride,
					      frame->pixels, frame->tex.w,
					      frame->tex.h);
		else if (be->scanoutbpp == 32)
			smol2d_c8_copy_lut32(out->pixels, out->stride,
					     frame->pixels, frame->tex.w,
					     frame->tex.h, be->lut32, be->rot180);
		else
			smol2d_c8_copy_lut16(out->pixels, out->stride,
					     frame->pixels, frame->tex.w,
					     frame->tex.h, be->lut16, be->rot180);
		surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
	} else if (!ge_reaches(be, frame, out) || ge_present(be, out, be->back)) {
		/*
		 * The engine first, which is asked even when the two differ in
		 * format: a blit carries a fourcc for each side and the hardware
		 * converts between them, so a 16 bit session into a 32 bit
		 * surface costs nothing here. What follows is for a machine with
		 * no engine, or one whose engine has refused a job.
		 */
		surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
		if (be->cs == SMOL2D_CS_RGB565 && be->scanoutbpp == 32)
			smol2d_rgb565_copy_argb32(out->pixels, out->stride,
						  (const uint16_t *) frame->pixels,
						  frame->stride, frame->tex.w,
						  frame->tex.h, be->rot180);
		else if (be->rot180)
			smol2d_px_copy_rot180(out->pixels, out->stride,
					      frame->pixels, frame->stride,
					      frame->tex.w, frame->tex.h, be->bpp);
		else
			smol2d_px_copy(out->pixels, out->stride, frame->pixels,
				       frame->stride, frame->tex.w, frame->tex.h,
				       be->bpp);
		surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
	}
}

/*
 * Only what changed goes over, which on a slow bus is most of the frame time.
 * The right way up only: a turned frame reads backwards a pixel at a time
 * whatever is copied, and the engine, where there is one, moves the whole
 * frame in less time than the CPU takes to decide not to.
 */
static void present_rects(struct drm_backend *be, struct drm_tex *out,
			  const struct drm_tex *frame, const struct damage *d)
{
	unsigned int i;

	surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

	for (i = 0; i < d->n; i++) {
		const struct smol2d_rect *r = &d->rects[i];
		const uint8_t *from = frame->pixels + (size_t)r->y * frame->stride +
				      (size_t)r->x * be->bpp;
		uint8_t *to = out->pixels + (size_t)r->y * out->stride +
			      (size_t)r->x * (be->scanoutbpp / 8);

		if (be->cs == SMOL2D_CS_C8 && be->scanoutbpp == 16)
			smol2d_c8_expand16(to, out->stride, from, frame->stride,
					   r->w, r->h, be->lut16);
		else if (be->cs == SMOL2D_CS_C8 && be->scanoutbpp == 32)
			smol2d_c8_expand32(to, out->stride, from, frame->stride,
					   r->w, r->h, be->lut32);
		else if (be->cs == SMOL2D_CS_RGB565 && be->scanoutbpp == 32)
			smol2d_rgb565_copy_argb32(to, out->stride,
						  (const uint16_t *)from,
						  frame->stride, r->w, r->h,
						  false);
		else
			smol2d_px_copy(to, out->stride, from, frame->stride,
				       r->w, r->h, be->bpp);
	}

	surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

/*
 * The packed frame: one rectangle covering everything this buffer is behind
 * on, as indices, with the palette in front. A frame's worth of damage is
 * nearly always one region anyway, and the header is the only place a
 * rectangle can go -- the kernel is only ever told about the rows it took.
 */
static void present_packed(struct drm_backend *be, struct drm_tex *out,
			   const struct drm_tex *frame, const struct damage *d)
{
	struct smol2d_rect r = { 0, 0, frame->tex.w, frame->tex.h };
	uint8_t *p = out->pixels;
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
		p[0] = (uint8_t)(be->lut32[i] >> 16);
		p[1] = (uint8_t)(be->lut32[i] >> 8);
		p[2] = (uint8_t)be->lut32[i];
	}

	for (row = 0; row < r.h; row++, p += r.w)
		memcpy(p, frame->pixels + (size_t)(r.y + (int)row) * frame->stride +
		       (unsigned int)r.x, r.w);

	be->packed_len = SMOL2D_C8P_PAYLOAD + (size_t)r.w * r.h;
}

/*
 * SMOL2D_STAMP=1: a frame counter in the top left corner of every frame
 * that goes to the display, 16 bits as 16 blocks of 8x8 pixels (white =
 * 1, black = 0, most significant first), drawn after the frame. For
 * measuring what a display really shows, frame by frame (sonnetfw's
 * scanstamp reads it back from the A4000's scan-out at every vblank).
 * 32 bits a pixel only.
 */
static void stamp(struct drm_backend *be, struct drm_tex *out)
{
	static int on = -1;
	static unsigned int count;
	unsigned int x, y, b;

	if (on < 0) {
		const char *e = getenv("SMOL2D_STAMP");

		on = e && *e == '1';
	}
	if (!on || !out->pixels || be->scanoutbpp != 32 || be->packed ||
	    out->tex.w < 128 || out->tex.h < 8)
		return;
	count++;
	for (b = 0; b < 16; b++) {
		uint32_t v = (count >> (15 - b)) & 1 ? 0x00ffffff : 0;

		for (y = 0; y < 8; y++)
			for (x = 0; x < 8; x++)
				((uint32_t *)(out->pixels + (size_t)y * out->stride))[b * 8 + x] = v;
	}
}

/*
 * Hand the kernel the same rectangles. Drivers that keep the screen in their
 * own memory copy only these instead of the lot; the ones that scan out of our
 * buffer directly have no dirty handler at all and the ioctl comes back as
 * ENOSYS, so ask once and take the answer. Only for a framebuffer of ours: a
 * surface somebody else owns is theirs to report.
 */
static void hint(struct drm_backend *be, const struct drm_tex *out,
		 const struct damage *d)
{
	struct drm_clip_rect clips[MAXDAMAGE];
	unsigned int i, n;

	if (!be->owned || be->nodirty || (!d->n && !d->all))
		return;

	/* the packed frame: the rows it took, whatever rectangle it describes */
	if (be->packed) {
		unsigned int rows = (unsigned int)((be->packed_len + out->stride - 1) /
						   out->stride);

		if (!rows)
			return;
		clips[0].x1 = 0;
		clips[0].y1 = 0;
		clips[0].x2 = (unsigned short)out->tex.w;
		clips[0].y2 = (unsigned short)rows;
		if (smoldrm_dirtyfb(be->card, out->buffer.fbid, clips, 1))
			be->nodirty = true;
		return;
	}

	if (d->all) {
		clips[0].x1 = 0;
		clips[0].y1 = 0;
		clips[0].x2 = (unsigned short)out->tex.w;
		clips[0].y2 = (unsigned short)out->tex.h;
		n = 1;
	} else {
		for (i = 0; i < d->n; i++) {
			const struct smol2d_rect *r = &d->rects[i];

			clips[i].x1 = (unsigned short)r->x;
			clips[i].y1 = (unsigned short)r->y;
			clips[i].x2 = (unsigned short)(r->x + (int)r->w);
			clips[i].y2 = (unsigned short)(r->y + (int)r->h);
		}
		n = d->n;
	}

	if (smoldrm_dirtyfb(be->card, out->buffer.fbid, clips, n))
		be->nodirty = true;
}

int smol2d_present(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *out;
	const struct drm_tex *frame;
	struct damage *d;

	if (!be)
		return -1;

	out = &be->scanout[be->back];
	frame = &be->backbuffer;
	d = &be->damage[be->back];

	/* never into the one the panel is reading */
	if (!be->owned && be->nscanout > 1)
		ring_wait(be, be->back);

	/*
	 * With SMOL2D_STAMP, where a frame's time goes: drawing (from the last
	 * present to this one), waiting for the last flip, copying. Every 5 s:
	 * means and maxima, and how many frames took over 60 ms.
	 */
	static uint64_t last, t_stat;
	static double sum_draw, sum_wait, sum_copy, max_draw, max_wait, max_copy;
	static unsigned int n, slow, slow_wait;
	uint64_t ta = now_ns(), tb, tc;

	/* nor into the one the last flip is taking off the panel */
	flip_wait(be);
	tb = now_ns();

	/*
	 * Nothing drawn since this buffer was last written means it already
	 * holds the frame; the flip still happens, so the pacing does too.
	 */
	if (be->packed)
		present_packed(be, out, frame, d);
	else if (be->scaling)
		present_scaled(be, out, frame);
	else if (d->all || be->rot180 || ge_reaches(be, frame, out))
		present_whole(be, out, frame);
	else if (d->n)
		present_rects(be, out, frame, d);
	stamp(be, out);

	tc = now_ns();
	if (getenv("SMOL2D_STAMP") && last) {
		double dr = (ta - last) / 1e6, w = (tb - ta) / 1e6, cp = (tc - tb) / 1e6;

		sum_draw += dr; sum_wait += w; sum_copy += cp;
		if (dr > max_draw) max_draw = dr;
		if (w > max_wait) max_wait = w;
		if (cp > max_copy) max_copy = cp;
		if (tc - last > 60000000ull) {
			slow++;
			if (w > dr && w > cp)
				slow_wait++;
		}
		n++;
		if (tc - t_stat > 5000000000ull) {
			fprintf(stderr, "smol2d: %u frames: draw %.1f ms (max %.1f), wait for the "
				"flip %.1f (max %.1f), copy %.1f (max %.1f); %u over 60 ms, %u of "
				"them mostly waiting\n", n, sum_draw / n, max_draw, sum_wait / n,
				max_wait, sum_copy / n, max_copy, slow, slow_wait);
			n = slow = slow_wait = 0;
			sum_draw = sum_wait = sum_copy = max_draw = max_wait = max_copy = 0;
			t_stat = tc;
		}
	}
	last = tc;

	if (!be->scaling)
		hint(be, out, d);
	damage_reset(d);

	if (flip_to(be, be->back))
		return -1;

	be->back = be->noflip ? be->front : (be->back + 1) % be->nscanout;
	pace(be);

	return 0;
}

/*
 * Put the panel back on the first buffer of the ring and leave it there.
 *
 * For handing the screen to a program that does not know about the ring. Such a
 * program is given the first buffer and only the first buffer - that is what
 * SMOL2D_SURFACE_FD has always been - and draws into it without telling anybody,
 * so if the panel is left on one of the others its frames are written somewhere
 * nothing is scanning out and the screen keeps whatever was on it. Flipping back
 * here costs one frame and means every program built before the ring existed
 * carries on working exactly as it did.
 *
 * The current frame goes into that buffer on the way past, so the panel is not
 * showing something stale in the gap before the program's first frame.
 */
int smol2d_park(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;

	if (!be)
		return -1;

	if (be->owned || be->nscanout < 2)
		return 0;

	be->back = 0;

	return smol2d_present(be);
}

void smol2d_close(void *backend_cntx)
{
#ifdef SMOL2D_HAVE_SMOLBUS
	struct drm_backend *be = backend_cntx;
#endif

	if (!backend_cntx)
		return;

#ifdef SMOL2D_HAVE_SMOLBUS
	if (be->onbus) {
		if (be->waited)
			printf("smol2d: waited for the panel %u time%s\n",
			       be->waited, be->waited == 1 ? "" : "s");
		smolbus_close(&be->bus);
		be->onbus = false;
	}
#endif

	backend_destroy(backend_cntx);
}
