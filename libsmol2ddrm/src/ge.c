#include "drm_backend.h"

/*
 * The GE. Everything here compiles away without libge, and with it every
 * entry point still asks smol2ddrm_ge_usable() first, so a session without the engine
 * - no device, an indexed colourspace, a surface it cannot reach, an op it
 * cannot do - is the software paths in smol2ddrm.c and nothing else.
 */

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
		if (!smol2ddrm_ge_register(be, &be->scanout[i])) {
			smol2ddrm_ge_close(be);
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
void smol2ddrm_ge_blit(struct drm_backend *be, struct ge_batch *batch,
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
