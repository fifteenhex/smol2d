#include "drm_backend.h"

/*
 * The SigmaStar GE. Built only with libge; callers check
 * smol2ddrm_ge_reaches() or smol2ddrm_ge_usable() first and otherwise take
 * the software paths in smol2ddrm.c.
 */

/*
 * Below this many pixels a fill is faster on the CPU than as a job (an ioctl
 * that waits for the engine). SMOL2D_GE_MIN_PIXELS overrides it.
 */
#define GE_MIN_PIXELS		4096

/*
 * Consecutive failed jobs before the engine is dropped for the session. A
 * failed job is redrawn on the CPU.
 */
#define GE_MAX_FAILURES		8

/*
 * The engine's vertex registers are 12 bits, 4079 across and 4095 down, and
 * its pitch registers 13 bits. A surface past those is one it cannot reach.
 */
#define GE_MAX_W		4080
#define GE_MAX_H		4096
#define GE_MAX_PITCH		8191

bool smol2ddrm_ge_register(struct drm_backend *be, struct drm_tex *t)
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

void smol2ddrm_ge_unregister(struct drm_backend *be, struct drm_tex *t)
{
	if (!t->ge.handle)
		return;

	/* closing the device dropped every handle with it */
	if (be->ge.fd >= 0)
		libge_unregister_buffer(&be->ge, t->ge.handle);
	t->ge.handle = 0;
}

bool smol2ddrm_ge_reaches(const struct drm_backend *be, const struct drm_tex *src,
			  const struct drm_tex *dst)
{
	return be->hasge && dst->ge.handle && (!src || src->ge.handle);
}

/* The present blits name the backbuffer, so they go when it does */
void smol2ddrm_ge_freepresentjobs(struct drm_backend *be)
{
	unsigned int i;

	for (i = 0; i < NBUFFERS; i++) {
		if (be->presentjob[i])
			libge_free_job(&be->ge, be->presentjob[i]);
		be->presentjob[i] = 0;
	}
}

void smol2ddrm_ge_close(struct drm_backend *be)
{
	unsigned int i;

	/* the device, not hasge: an engine given up on is still open */
	if (be->ge.fd < 0)
		return;

	smol2ddrm_ge_freepresentjobs(be);
	for (i = 0; i < be->nscanout; i++)
		smol2ddrm_ge_unregister(be, &be->scanout[i]);
	smol2ddrm_ge_unregister(be, &be->backbuffer);
	libge_close(&be->ge);
	be->ge.fd = -1;
	be->hasge = false;
}

/* Before anything else: no device yet */
void smol2ddrm_ge_init(struct drm_backend *be)
{
	be->ge.fd = -1;
}

/* Why the engine is not in use, or NULL when it is */
const char *smol2ddrm_ge_open(struct drm_backend *be)
{
	unsigned int i;

	/* the engine speaks RGB only; there is no C8 in it */
	if (be->cs == SMOL2D_CS_C8)
		return "not a GE colourspace";
	be->fourcc = smol2ddrm_csfourcc(be->cs);

	if (getenv("SMOL2D_NOGE"))
		return "SMOL2D_NOGE is set";

	if (libge_open(&be->ge))
		return "no GE device";

	/*
	 * Surfaces are registered once and referred to by handle; without
	 * registration every job maps and unmaps both buffers.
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
		if (!smol2ddrm_ge_register(be, &be->scanout[i])) {
			smol2ddrm_ge_close(be);
			return "scan-out buffer is out of the GE's reach";
		}
	}

	return NULL;
}

/*
 * Whether a fill of w x h is worth the engine. Blits use ge_reaches() only:
 * their source is a dumb buffer, which is slow for the CPU to read.
 */
bool smol2ddrm_ge_usable(const struct drm_backend *be, const struct drm_tex *src,
			 const struct drm_tex *dst, unsigned int w, unsigned int h)
{
	return smol2ddrm_ge_reaches(be, src, dst) && w * h >= be->geminpixels;
}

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

			smol2ddrm_sw_fill(be, batch->dst, (int)op->rectfill.x0,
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

			smol2ddrm_sw_blit(be, batch->dst, batch->src, &from,
					  (int)op->bitblt.dst_x0, (int)op->bitblt.dst_y0,
					  key, 0, SMOL2D_ROP_COPY, NULL);
		}
	}
}

void smol2ddrm_ge_flush(struct drm_backend *be, struct ge_batch *batch)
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
		smol2ddrm_ge_flush(be, batch);

	batch->src = src;
	batch->dst = dst;

	return &batch->ops[batch->n++];
}

/* A fill of a rectangle already clipped to the destination */
void smol2ddrm_ge_fill(struct drm_backend *be, struct ge_batch *batch,
		       struct drm_tex *dst, unsigned int x, unsigned int y,
		       unsigned int w, unsigned int h,
		       const struct smol2d_colour *colour)
{
	struct mstar_ge_opdata *op = ge_batch_add(be, batch, NULL, dst);

	/*
	 * Corners are inclusive. The fill is not blended: the colour's alpha is
	 * written into the destination where the format has room for it.
	 */
	libge_filljob_fillrect(op, x, y, x + w - 1, y + h - 1,
			       255 - colour->transparency,
			       colour->chunky.r, colour->chunky.g,
			       colour->chunky.b);
}

/*
 * A blit of w x h of src from sx, sy, already clipped to the destination.
 * The engine has no raster op or mask, and flips are left to the CPU too.
 */
void smol2ddrm_ge_blit(struct drm_backend *be, struct ge_batch *batch,
		       struct drm_tex *dst, const struct drm_tex *src,
		       unsigned int sx, unsigned int sy, unsigned int x,
		       unsigned int y, unsigned int w, unsigned int h)
{
	struct mstar_ge_opdata *op = ge_batch_add(be, batch, src, dst);

	/* a copy, not a blend; the colour key is a raw source pixel */
	if (src->key < 0)
		libge_filljob_blit_copy(op, sx, sy, x, y, x + w - 1, y + h - 1,
					MSTAR_GE_ROTATION_0);
	else
		libge_filljob_blit_colorkey(op, sx, sy, x, y, x + w - 1,
					    y + h - 1, (uint32_t)src->key, true);
}

/*
 * The frame onto a scan-out buffer, rotated if set. Where the driver supports
 * compiled jobs the blit is compiled once per scan-out buffer and fired after
 * that; otherwise it is queued each frame.
 */
int smol2ddrm_ge_present(struct drm_backend *be, struct drm_tex *dst,
			 unsigned int which)
{
	struct mstar_ge_opdata op = { 0 };
	unsigned int rotation = be->rot180 ? MSTAR_GE_ROTATION_180 :
					     MSTAR_GE_ROTATION_0;
	int ret;

	if (be->presentjobrot180 != be->rot180)
		smol2ddrm_ge_freepresentjobs(be);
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

		/* fall back to the queued job */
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
