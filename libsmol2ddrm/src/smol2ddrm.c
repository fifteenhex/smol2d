#ifndef NOLIBC
#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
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

#include <smol2d.h>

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

static void sw_blit(const struct drm_backend *be, struct drm_tex *dst,
		    const struct drm_tex *src, unsigned int x, unsigned int y,
		    int key)
{
	if (be->bpp == 1)
		smol2d_c8_blit(dst->pixels, dst->tex.w, dst->tex.h,
			       src->pixels, src->tex.w, src->tex.h, x, y, key);
	else
		smol2d_px_blit(dst->pixels, dst->tex.w, dst->tex.h, dst->stride,
			       src->pixels, src->tex.w, src->tex.h, src->stride,
			       be->bpp, x, y, key);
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
			int key = -1;

			if (op->bitblt.flags & MSTAR_GE_BLIT_SRC_COLORKEY)
				key = (int)op->bitblt.colorkey;

			sw_blit(be, batch->dst, batch->src, op->bitblt.dst_x0,
				op->bitblt.dst_y0, key);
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

/* A blit of the top left w x h of src, already clipped to the destination */
static void ge_blit(struct drm_backend *be, struct ge_batch *batch,
		    struct drm_tex *dst, const struct drm_tex *src,
		    unsigned int x, unsigned int y, unsigned int w,
		    unsigned int h)
{
	struct mstar_ge_opdata *op = ge_batch_add(be, batch, src, dst);

	/*
	 * A copy, not a blend: RGB565 has no alpha to blend with and an
	 * ARGB8888 texture is carried across as it is. The colour key is a
	 * raw source pixel to the engine as it is to us.
	 */
	if (src->key < 0)
		libge_filljob_blit_copy(op, 0, 0, x, y, x + w - 1, y + h - 1,
					MSTAR_GE_ROTATION_0);
	else
		libge_filljob_blit_colorkey(op, 0, 0, x, y, x + w - 1, y + h - 1,
					    (uint32_t)src->key, true);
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
			   unsigned int x, unsigned int y, unsigned int w,
			   unsigned int h)
{
	(void)be;
	(void)batch;
	(void)dst;
	(void)src;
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
	}

	return "?";
}

static uint32_t csfourcc(enum smol2d_colourspace cs)
{
	switch (cs) {
	case SMOL2D_CS_C8:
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
		 * otherwise RGB565 and the palette applied by present(). C8 is
		 * not universal: ADDFB fails with -EINVAL when no plane carries
		 * the format, which is the case on the SigmaStar GOP, so the
		 * failure is a fallback and not an error. Checked on the first
		 * buffer and then kept to, so the two buffers can never end up
		 * different formats.
		 */
		if (scanout_init(be, &be->scanout[0], 8, DRM_FORMAT_C8)) {
			fourcc = DRM_FORMAT_RGB565;
			be->scanoutbpp = 16;
			if (scanout_init(be, &be->scanout[0], 16, fourcc))
				return -1;
		}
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

static void backend_destroy(struct drm_backend *be)
{
	unsigned int i;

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

	if (!smol2d_cs_bpp(cs))
		return NULL;

	be = calloc(1, sizeof(*be));
	if (!be)
		return NULL;

	be->card = -1;
	be->cs = cs;
	be->bpp = smol2d_cs_bpp(cs);
	be->start = now_ns();
	be->backbuffer.dmabuf = -1;
#ifdef SMOL2D_HAVE_GE
	be->ge.fd = -1;
#endif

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
	noge = ge_open(be);
	if (tex_init(be, &be->backbuffer, be->mode.hdisplay, be->mode.vdisplay))
		return -1;
#ifdef SMOL2D_HAVE_GE
	if (be->hasge && !be->backbuffer.ge.handle) {
		tex_release(be, &be->backbuffer);
		ge_close(be);
		noge = "backbuffer is out of the GE's reach";
		if (tex_init(be, &be->backbuffer, be->mode.hdisplay, be->mode.vdisplay))
			return -1;
	}
#endif
	be->backbuffer.builtin = true;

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
	struct drm_backend *be;

	be = backend_new(cs);
	if (!be)
		return -1;

	be->card = smoldrm_open(getenv("SMOL2D_DRM_CARD"));
	if (be->card < 0)
		goto err;
	be->owned = true;

	if (smoldrm_getresources(be->card, &res))
		goto err;

	if (findoutput(be->card, &res, &be->conn_id, &be->crtc_id, &be->mode))
		goto err;

	if (scanout_create(be))
		goto err;

	if (smoldrm_attachdumbbuffertocrtc(&be->scanout[0].buffer, be->conn_id,
					   be->crtc_id, &be->mode))
		goto err;

	be->back = 1;

	printf("smol2d: owning the display, %ux%u\n", be->mode.hdisplay,
	       be->mode.vdisplay);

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
	card = getenv("SMOL2D_DRM_CARD");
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
	 * With a 16bpp scan-out buffer the palette is ours to apply in present()
	 * and the CRTC's CLUT is a gamma ramp over finished colours - loading the
	 * palette into it would mangle them, so it is left alone. And a C8
	 * surface of somebody else's has a CLUT that is theirs to load.
	 */
	if (be->scanoutbpp != 8 || !be->owned)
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
		memset(drmtex->pixels, (int)pixel, (size_t)w * h);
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
		const struct drm_tex *from;
		unsigned int w, h;

		if (!sprite || !sprite->tex)
			continue;

		from = (const struct drm_tex *)sprite->tex;

		if (sprite->x >= drmtex->tex.w || sprite->y >= drmtex->tex.h)
			continue;

		w = from->tex.w < drmtex->tex.w - sprite->x ? from->tex.w :
							      drmtex->tex.w - sprite->x;
		h = from->tex.h < drmtex->tex.h - sprite->y ? from->tex.h :
							      drmtex->tex.h - sprite->y;

		if (ge_reaches(be, from, drmtex)) {
			ge_blit(be, &batch, drmtex, from, sprite->x, sprite->y, w, h);
			continue;
		}

		ge_flush(be, &batch);
		sw_blit(be, drmtex, from, sprite->x, sprite->y, from->key);
	}

	ge_flush(be, &batch);

	return 0;
}

/* stub */
int smol2d_waitkey(void *backend_cntx, unsigned int timeout)
{
	(void)timeout;

	return backend_cntx ? 0 : -1;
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
 * settle in advance is settled here: which surface each op draws into. Running
 * it does none of that again, so a frame costs the dynamic fields the caller
 * wrote and the paint itself.
 */
struct pipeline_op {
	struct drm_tex *dst;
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

		if (ops[i].type != SMOL2D_OP_FILL || !dst) {
			smol2d_pipeline_destroy(backend_cntx, p);
			return -1;
		}

		p->ready[i].dst = dst;
	}

	*pipeline = p;
	return 0;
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
		struct drm_tex *dst = pipeline->ready[i].dst;
		int x = op->fill.rect.x, y = op->fill.rect.y;
		unsigned int w = op->fill.rect.w, h = op->fill.rect.h;

		if (!w || !h)
			continue;

		if (!smol2d_rect_clip(&x, &y, &w, &h, dst->tex.w, dst->tex.h))
			continue;

		if (ge_usable(be, NULL, dst, w, h)) {
			ge_fill(be, &batch, dst, (unsigned int)x, (unsigned int)y,
				w, h, &op->fill.colour);
			continue;
		}

		ge_flush(be, &batch);
		sw_fill(be, dst, x, y, w, h,
			smol2d_colour_pixel(be->cs, &op->fill.colour), NULL);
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
static int flip_to(struct drm_backend *be, unsigned int index)
{
	struct drm_tex *out = &be->scanout[index];

	if (!be->owned) {
		if (be->nscanout > 1)
			ring_show(be, index);
		return 0;
	}

	if (smoldrm_pageflip(be->card, be->crtc_id, out->buffer.fbid)) {
		smoldrm_waitforvblank(be->card);

		if (smoldrm_pageflip(be->card, be->crtc_id, out->buffer.fbid))
			return smoldrm_attachdumbbuffertocrtc(&out->buffer,
							      be->conn_id,
							      be->crtc_id,
							      &be->mode);
	}

	return 0;
}

/*
 * A frame smaller than the display, stretched on the way out: nearest
 * neighbour, the palette applied in the same pass, into the scan-out buffer
 * the panel is not reading, and then a flip.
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
	if (be->veu) {
		smol2d_c8_copy_lut16(be->stage, sw * 2, frame->pixels, sw, sh,
				     be->lut16, false);

		if (!veu_start(be->veu, be->stage_phys, sw, sh, sw * 2,
			       be->scanout_phys[be->back], dw, dh,
			       out->stride, dh)) {
			veu_wait(be->veu);
			flip_to(be, be->back);
			be->back = (be->back + 1) % be->nscanout;
			pace(be);

			return 0;
		}

		/* it has stopped answering: finish this frame on the CPU */
		veu_teardown(be);
	}
#endif

	surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
	smol2d_c8_scale_lut16(out->pixels, out->stride, dw, dh, frame->pixels,
			      sw, sh, be->lut16);
	surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

	flip_to(be, be->back);
	be->back = (be->back + 1) % be->nscanout;
	pace(be);

	return 0;
}

int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	struct drm_backend *be = backend_cntx;

	if (!be || !w || !h)
		return -1;

	/* only ever smaller, and only the case the stretch is written for */
	if (w > be->mode.hdisplay || h > be->mode.vdisplay)
		return -1;
	if (be->cs != SMOL2D_CS_C8 || be->scanoutbpp != 16)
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

int smol2d_present(void *backend_cntx)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *out;
	const struct drm_tex *frame;

	if (!be)
		return -1;

	out = &be->scanout[be->back];
	frame = &be->backbuffer;

	/* never into the one the panel is reading */
	if (!be->owned && be->nscanout > 1)
		ring_wait(be, be->back);

	if (be->scaling)
		return present_scaled(be, out, frame);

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

	if (flip_to(be, be->back))
		return -1;

	be->back = (be->back + 1) % be->nscanout;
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
