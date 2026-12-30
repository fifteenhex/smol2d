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
 * A frame smaller than the display, stretched on the way out: nearest
 * neighbour, the palette applied in the same pass, into the scan-out buffer
 * the panel is not reading. The whole frame every time: a stretched rectangle
 * does not land on whole pixels, and the pass is the one a software renderer
 * asked for to make everything else cheap.
 */
int smol2ddrm_present_scaled(struct drm_backend *be, struct drm_tex *out,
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
	if (be->veu && be->cs == SMOL2D_CS_C8 && !be->rot180) {
		smol2d_c8_copy_lut16(be->stage, sw * 2, frame->pixels, sw, sh,
				     be->lut16, false);

		if (!veu_start(be->veu, be->stage_phys, sw, sh, sw * 2,
			       be->scanout_phys[be->back], dw, dh,
			       out->stride, dh) && !veu_wait(be->veu))
			return 0;

		/* it has stopped answering: finish this frame on the CPU */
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
