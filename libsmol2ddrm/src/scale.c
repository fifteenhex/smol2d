/*
 * A backbuffer smaller than the display, stretched on the way out
 * (smol2d_setsource()): on the CPU, or the SH-Mobile VEU where there is one.
 */
#include "drm_backend.h"

#if defined(SMOL2D_HAVE_VEU) && !defined(NOLIBC)
#include <sys/stat.h>
#include <sys/sysmacros.h>
#endif

#ifdef SMOL2D_HAVE_VEU
/*
 * The VEU needs a staging buffer it can read for the palette-expanded frame
 * and the physical address of each scan-out buffer; without any of them the
 * stretch is done in software. Off unless SMOL2D_VEU is set: the VEU is about
 * four times slower than the CPU at this, so it only helps to free the CPU.
 */
static void veu_setup(struct drm_backend *be)
{
	size_t need = (size_t)be->backbuffer.tex.w * be->backbuffer.tex.h * 2;
	unsigned int i, card = 0;
	struct stat st;

	if (!getenv("SMOL2D_VEU"))
		return;

	if (be->card >= 0 && !fstat(be->card, &st))
		card = minor(st.st_rdev);

	be->veu = veu_open();
	if (!be->veu)
		return;

	be->stage = veu_staging(be->veu, need, &be->stage_phys);
	if (!be->stage)
		goto give_up;

	for (i = 0; i < be->nscanout; i++) {
		be->scanout_phys[i] = veu_fb_phys(card, be->scanout[i].buffer.fbid);
		if (!be->scanout_phys[i])
			goto give_up;
	}

	return;
give_up:
	veu_close(be->veu);
	be->veu = NULL;
}

void smol2ddrm_veu_teardown(struct drm_backend *be)
{
	if (be->veu) {
		veu_close(be->veu);
		be->veu = NULL;
	}
}
#else
static void veu_setup(struct drm_backend *be) { (void) be; }
#endif

/* A 16 bit picture turned round in place */
static void turn16(uint8_t *pixels, unsigned int stride, unsigned int w,
		   unsigned int h)
{
	unsigned int y, x;

	for (y = 0; y < (h + 1) / 2; y++) {
		uint16_t *top = (uint16_t *)(pixels + (size_t)y * stride);
		uint16_t *bot = (uint16_t *)(pixels + (size_t)(h - 1 - y) * stride);
		unsigned int n = top == bot ? w / 2 : w;

		for (x = 0; x < n; x++) {
			uint16_t p = top[x];

			top[x] = bot[w - 1 - x];
			bot[w - 1 - x] = p;
		}
	}
}

/*
 * Stretch the frame into the scan-out buffer, nearest neighbour, applying the
 * palette in the same pass. Always the whole frame: a stretched rectangle
 * does not land on whole pixels.
 */
int smol2ddrm_present_scaled(struct drm_backend *be, struct drm_tex *out,
			     const struct drm_tex *frame)
{
	unsigned int sw = frame->tex.w, sh = frame->tex.h;
	unsigned int dw = out->tex.w, dh = out->tex.h;

#ifdef SMOL2D_HAVE_VEU
	/*
	 * Expand the palette into the staging buffer and have the VEU stretch
	 * it into the scan-out buffer. Splitting the frame between VEU and CPU
	 * does not pay, as both contend for the same memory.
	 */
	if (be->veu && be->cs == SMOL2D_CS_C8 && !be->rot180) {
		smol2d_c8_copy_lut16(be->stage, sw * 2, frame->pixels, sw, sh,
				     be->lut16, false);

		if (!veu_start(be->veu, be->stage_phys, sw, sh, sw * 2,
			       be->scanout_phys[be->back], dw, dh,
			       out->stride, dh) && !veu_wait(be->veu))
			return 0;

		/* the VEU failed: drop it and finish this frame on the CPU */
		smol2ddrm_veu_teardown(be);
	}
#endif

	smol2ddrm_surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
	if (be->cs == SMOL2D_CS_C8)
		smol2d_c8_scale_lut16(out->pixels, out->stride, dw, dh,
				      frame->pixels, sw, sh, be->lut16);
	else
		smol2d_px_scale16(out->pixels, out->stride, dw, dh,
				  frame->pixels, frame->stride, sw, sh);
	if (be->rot180)
		turn16(out->pixels, out->stride, dw, dh);
	smol2ddrm_surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);

	return 0;
}

/* A new backbuffer of w x h; the old one is kept if there is no room for it */
static int replace_backbuffer(struct drm_backend *be, unsigned int w,
			      unsigned int h)
{
	struct drm_tex t;

	if (smol2ddrm_tex_init(be, &t, w, h))
		return -1;

	smol2ddrm_tex_release(be, &be->backbuffer);
	be->backbuffer = t;
	be->backbuffer.builtin = true;
	smol2ddrm_ge_freepresentjobs(be);
	smol2ddrm_damage_all(be);

	return 0;
}

int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	struct drm_backend *be = backend_cntx;

	if (!be || !w || !h)
		return -1;

	/* only smaller, C8 or 16bpp sessions, onto a 16bpp scan-out buffer */
	if (w > be->mode.hdisplay || h > be->mode.vdisplay)
		return -1;
	if (be->scanoutbpp != 16)
		return -1;
	if (be->cs != SMOL2D_CS_C8 && smol2d_cs_bpp(be->cs) != 2)
		return -1;

	if (w == be->backbuffer.tex.w && h == be->backbuffer.tex.h)
		return 0;

	if (replace_backbuffer(be, w, h))
		return -1;

	smol2ddrm_veu_teardown(be);
	be->scaling = w != be->mode.hdisplay || h != be->mode.vdisplay;
	if (!be->scaling)
		return 0;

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
