// SPDX-License-Identifier: GPL-3.0-or-later

/*
 * smol2d on smolnvda: an NVIDIA nv30/nv40 card doing the stretch.
 *
 * The bargain this backend exists for.  A program draws a small indexed
 * frame - 341x256, say - and wants it on a 1920x1080 screen.  The DRM backend
 * does that on the CPU, expanding the palette while it scales, which is two
 * million pixels of work a frame.  Here the CPU expands the palette into a
 * staging buffer the size of the *game* frame, and the card's SIFM engine
 * scales that to the size of the *screen*: 87 thousand pixels of CPU work
 * instead of two million, and the enlargement comes out bilinear filtered
 * because the hardware filters for free.
 *
 * It is the 2D engine, not the 3D one.  Nothing here compiles a shader or
 * touches mesa; see smolnvda's doc/design.md for why SIFM is the right engine
 * for this and what it cost to get right.
 *
 * Scope, stated plainly: this implements the nine entry points a program that
 * draws its own frames needs - init, setsource, getbackbuffer, setpalette,
 * tex_load, present, getkey, getticks, close.  The rest of smol2d's API is
 * the drawing library, and a program using *that* wants the DRM backend,
 * which has all of it.  The unimplemented entry points return -ENOSYS rather
 * than being absent, so a link against this archive fails at the call and not
 * mysteriously at build time.
 */
/*
 * smoldrm.h uses ioctl, mmap and the PROT_/MAP_ constants without including
 * anything for them, so these have to come first and in this order.
 */
#ifndef NOLIBC
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#endif

#include <smol2d.h>
#include <smol2d_keys.h>
#include <smoldrm.h>
#include <smolinput.h>
#include <linux/input-event-codes.h>

#include "smolnvda_blit.h"

/* How many scan-out buffers. Two, so a frame is never blitted into the
 * buffer the CRTC is reading. */
#define NSCAN 2

struct nvda_tex {
	struct smol2d_tex tex;		/* must be first: the public handle */
	uint8_t *pixels;		/* indexed, w * h, ours */
};

struct nvda_backend {
	int card;
	struct smolnvda nv;
	bool nvopen;

	/* the display */
	uint32_t conn_id, crtc_id;
	struct drm_mode_modeinfo mode;
	struct smoldrm_dumbbuffer scan[NSCAN];
	struct smolnvda_bo scanbo[NSCAN];
	struct smolnvda_surf scansurf[NSCAN];
	unsigned int nscan, front;
	bool flipping;			/* a flip asked for and not yet landed */
	bool modeset_done;

	/* the palette-expanded frame the card reads */
	struct smolnvda_bo stage;
	struct smolnvda_surf stagesurf;
	unsigned int stagepitch;

	/* what the program draws into */
	struct nvda_tex back;

	uint32_t lut[256];
	enum smol2d_colourspace cs;

	struct smolinput_keyboard keyboard;
	bool haskeyboard;

	uint64_t t0_ms;
	unsigned long dropped;		/* flips the kernel was too busy for */

	/* SMOL2D_NVDA_CHECK: verify the card's output against arithmetic */
	bool check;
	unsigned long checked, wrong;

	/* SMOL2D_NVDA_SHOT: dump the scan-out buffer as PPM */
	const char *shot;
	unsigned int shot_at, shot_every, frame;
};

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* ------------------------------------------------------------------ */
/* Display setup                                                       */
/* ------------------------------------------------------------------ */

/*
 * Pick the card.
 *
 * SMOL2D_DRM_CARD, then card1, then card0.  card1 before card0 on purpose,
 * and it is not an arbitrary preference: on the machine this was written for
 * there are two NVIDIA cards, the monitor is on the second one, and the first
 * has a DVI dummy plug in it.  A dummy plug presents EDID, so "the first card
 * with a connected output" picks the one nobody can see - which is exactly
 * what happened, and the game looked like it was failing to display when it
 * was displaying perfectly into a plug.
 *
 * So: the first card this backend can actually use, trying the ones more
 * likely to be an add-in card first, and nothing here is a substitute for
 * naming it outright when it matters.
 */
static int opencard(struct nvda_backend *be)
{
	static const char *const tries[] = {
		"/dev/dri/card1", "/dev/dri/card0",
		"/dev/dri/card2", "/dev/dri/card3",
	};
	const char *want = getenv("SMOL2D_DRM_CARD");
	unsigned int i;

	if (want && want[0]) {
		be->card = smoldrm_open(want);
		if (be->card < 0)
			printf("smol2dnvda: cannot open %s\n", want);
		return be->card;
	}

	for (i = 0; i < sizeof(tries) / sizeof(tries[0]); i++) {
		struct smolnvda nv;

		be->card = smoldrm_open(tries[i]);
		if (be->card < 0)
			continue;
		/* Usable means smolnvda recognises it, not merely that it
		 * opened: the other card here may be an nv30 we can drive or
		 * something we cannot, and finding out now is cheaper than
		 * failing after the modeset. */
		if (smolnvda_open_fd(&nv, be->card) == 0) {
			smolnvda_close(&nv);
			printf("smol2dnvda: using %s\n", tries[i]);
			return be->card;
		}
		smoldrm_close(be->card);
		be->card = -1;
	}

	printf("smol2dnvda: no card this backend can drive\n");
	return -1;
}

/*
 * The output and its mode.
 *
 * SMOL2D_DRM_MODE=WxH picks something other than the connector's preferred
 * mode, which is how a program asks for a smaller screen - and at a 3x
 * stretch the difference between 1024x768 and 1920x1080 is most of the
 * frame's cost.
 */
static int findoutput(struct nvda_backend *be)
{
	struct drm_mode_card_res res = { 0 };
	const char *want = getenv("SMOL2D_DRM_MODE");
	unsigned int ww = 0, wh = 0;
	uint32_t conn_id;
	unsigned int i, j;
	int found = -1;

	if (want)
		sscanf(want, "%ux%u", &ww, &wh);

	if (smoldrm_getresources(be->card, &res))
		return -1;

	smoldrm_foreach_res_conn(i, &res, conn_id) {
		struct drm_mode_get_connector conn = { 0 };
		struct drm_mode_modeinfo *mode = NULL, *pick = NULL;
		uint32_t enc_id, crtc_id = 0;

		if (smoldrm_getconnector(be->card, conn_id, &conn))
			continue;
		if (!smoldrm_connectorisusable(&conn)) {
			smoldrm_cleanupconnector(&conn);
			continue;
		}

		smoldrm_foreach_conn_mode(j, &conn, mode) {
			if (!pick)
				pick = mode;	/* first is preferred */
			if (ww && mode->hdisplay == ww && mode->vdisplay == wh) {
				pick = mode;
				break;
			}
		}
		smoldrm_foreach_conn_enc(j, &conn, enc_id) {
			if (!smoldrm_getcrtcforencoder(be->card, &res,
						       enc_id, &crtc_id))
				break;
		}
		if (pick && crtc_id) {
			be->mode = *pick;
			be->conn_id = conn_id;
			be->crtc_id = crtc_id;
			found = 0;
		}
		smoldrm_cleanupconnector(&conn);
		if (!found)
			break;
	}

	smoldrm_cleanupresources(&res);
	return found;
}

/* ------------------------------------------------------------------ */
/* The smol2d entry points                                             */
/* ------------------------------------------------------------------ */

int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs)
{
	struct nvda_backend *be;
	unsigned int i;
	int ret;

	if (!backend_cntx)
		return -EINVAL;

	/*
	 * C8 only, and that is the point rather than a limitation: the whole
	 * reason to be here is a program with an indexed frame and a card
	 * that can expand and stretch it.  A true colour program has nothing
	 * to gain from the palette step and should use the DRM backend.
	 */
	/* the card expands the palette whatever the program called it */
	if (smol2d_cs_indexed(cs))
		cs = SMOL2D_CS_C8;
	if (cs != SMOL2D_CS_C8) {
		printf("smol2dnvda: only C8 sessions; this backend is the "
		       "palette-and-stretch one\n");
		return -ENOTSUP;
	}

	be = calloc(1, sizeof(*be));
	if (!be)
		return -ENOMEM;
	be->card = -1;
	be->cs = cs;

	if (opencard(be) < 0) {
		ret = -ENODEV;
		goto err;
	}
	if (findoutput(be)) {
		printf("smol2dnvda: no connected output with a usable mode\n");
		ret = -ENODEV;
		goto err;
	}

	/*
	 * One fd for both halves.  A GEM handle only means anything on the fd
	 * that made it, so the buffer KMS scans out and the buffer the engine
	 * writes have to come from the same file description.
	 */
	ret = smolnvda_open_fd(&be->nv, be->card);
	if (ret) {
		printf("smol2dnvda: smolnvda would not open the card: %d\n",
		       ret);
		goto err;
	}
	be->nvopen = true;

	ret = smolnvda_blit_init(&be->nv);
	if (ret) {
		printf("smol2dnvda: no 2D engine on this chipset (0x%02x): "
		       "%d\n", be->nv.chipset, ret);
		goto err;
	}

	/* Scan-out buffers at the mode's size, 32bpp. */
	for (i = 0; i < NSCAN; i++) {
		ret = smoldrm_createdumbbuffer(be->card, be->mode.hdisplay,
					       be->mode.vdisplay, 32,
					       &be->scan[i]);
		if (ret)
			break;
		if (smoldrm_mmapdumbbuffer(&be->scan[i]) ||
		    smoldrm_addfbdumbbuffer(&be->scan[i]) ||
		    smolnvda_bo_wrap(&be->nv, &be->scanbo[i],
				     be->scan[i].dmcb.handle)) {
			smoldrm_cleanupdumbbuffer(&be->scan[i]);
			break;
		}
		be->scansurf[i].bo = &be->scanbo[i];
		be->scansurf[i].width = be->mode.hdisplay;
		be->scansurf[i].height = be->mode.vdisplay;
		be->scansurf[i].pitch = be->scan[i].dmcb.pitch;
		be->scansurf[i].cpp = 4;
		/* Start black rather than whatever was in VRAM. */
		memset(be->scan[i].mapped, 0, be->scan[i].dmcb.size);
		be->nscan++;
	}
	if (be->nscan < 1) {
		printf("smol2dnvda: no scan-out buffer the display will take\n");
		ret = -ENOMEM;
		goto err;
	}

	printf("smol2dnvda: owning the display, %ux%u, chipset 0x%02x, "
	       "%u scan-out buffer%s\n",
	       be->mode.hdisplay, be->mode.vdisplay, be->nv.chipset,
	       be->nscan, be->nscan == 1 ? "" : "s");

	be->haskeyboard = smolinput_open(&be->keyboard,
					 getenv("SMOL2D_KEYBOARD")) == 0;
	if (be->haskeyboard)
		printf("smol2dnvda: reading keys from %s\n", be->keyboard.name);

	/*
	 * Until setsource() says otherwise the frame is the screen's size, so
	 * a program that asks how big the display is gets the right answer
	 * before it has decided what to draw.
	 */
	be->back.tex.w = be->mode.hdisplay;
	be->back.tex.h = be->mode.vdisplay;

	/*
	 * SMOL2D_NVDA_SHOT=path dumps one frame; with SMOL2D_NVDA_SHOT_EVERY=n
	 * it dumps every n frames as path.NNNN.ppm, which is how to see
	 * whether the thing is moving rather than merely on.
	 */
	be->shot = getenv("SMOL2D_NVDA_SHOT");
	be->shot_at = 60;
	if (getenv("SMOL2D_NVDA_SHOT_AT"))
		be->shot_at = (unsigned int)atoi(getenv("SMOL2D_NVDA_SHOT_AT"));
	if (getenv("SMOL2D_NVDA_SHOT_EVERY"))
		be->shot_every =
			(unsigned int)atoi(getenv("SMOL2D_NVDA_SHOT_EVERY"));

	be->check = getenv("SMOL2D_NVDA_CHECK") != NULL;
	if (be->check)
		printf("smol2dnvda: checking every frame against arithmetic, "
		       "point sampled - this is slow on purpose\n");

	be->t0_ms = now_ms();
	*backend_cntx = be;
	return 0;

err:
	smol2d_close(be);
	return ret;
}

int smol2d_init_surfaces(void **backend_cntx, enum smol2d_colourspace cs,
			 const struct smol2d_surface *surfaces,
			 unsigned int nsurfaces)
{
	/* Somebody else's buffers, by dma-buf. Not wired up here: this
	 * backend owns the display or it does nothing. */
	return -ENOSYS;
}

/* Until the last flip has landed */
static void flip_wait(struct nvda_backend *be)
{
	uint32_t type = 0;
	int ret;

	while (be->flipping) {
		ret = smoldrm_readevent(be->card, &type, NULL);
		if (ret == -EINTR)
			continue;
		if (ret || type == DRM_EVENT_FLIP_COMPLETE)
			be->flipping = false;
	}
}

/*
 * The frame the program draws into, and the staging buffer behind it.
 *
 * Two allocations: the indexed frame, which is ordinary memory because only
 * the CPU ever touches it, and the 32bpp staging buffer, which the card reads
 * and so has to be a GEM object.
 *
 * GART for the staging buffer when the kernel allows it.  The CPU writes this
 * buffer every frame and the card reads it once; system memory is much better
 * at the former and the card can reach it either way.  With
 * nouveau.pci_only_dma=1 - the configuration this project cares about, where
 * everything must live in the card's own 124 MiB - GART is refused and VRAM
 * is what is left, which still works and is what the domain check is for.
 */
int smol2d_setsource(void *backend_cntx, unsigned int w, unsigned int h)
{
	struct nvda_backend *be = backend_cntx;
	struct smolnvda_bo stage = { 0 };
	unsigned int pitch;
	uint32_t domain;
	uint8_t *pixels;
	int ret;

	if (!be || !w || !h)
		return -EINVAL;
	if (w > be->mode.hdisplay || h > be->mode.vdisplay)
		return -EINVAL;

	/* the new frame and staging buffer first, so a failure changes nothing */
	pixels = calloc((size_t)w * h, 1);
	if (!pixels)
		return -ENOMEM;

	pitch = smolnvda_blit_src_pitch(w, 4);
	domain = (be->nv.pushbuf_domains & NOUVEAU_GEM_DOMAIN_GART) ?
		 NOUVEAU_GEM_DOMAIN_GART : NOUVEAU_GEM_DOMAIN_VRAM;

	ret = smolnvda_bo_new(&be->nv, &stage, domain,
			      smolnvda_blit_src_size(w, h, 4), 0);
	if (!ret)
		ret = smolnvda_bo_map(&be->nv, &stage);
	if (ret) {
		printf("smol2dnvda: no staging buffer for %ux%u: %d\n",
		       w, h, ret);
		if (stage.handle)
			smolnvda_bo_free(&be->nv, &stage);
		free(pixels);
		return ret;
	}
	memset(stage.map, 0, smolnvda_blit_src_size(w, h, 4));

	/* the card may still be reading the old staging buffer */
	flip_wait(be);
	free(be->back.pixels);
	if (be->stage.handle) {
		smolnvda_bo_cpu_prep(&be->nv, &be->stage, true);
		smolnvda_bo_free(&be->nv, &be->stage);
	}

	be->back.pixels = pixels;
	be->back.tex.w = w;
	be->back.tex.h = h;
	be->stage = stage;
	be->stagepitch = pitch;
	be->stagesurf.bo = &be->stage;
	be->stagesurf.width = w;
	be->stagesurf.height = h;
	be->stagesurf.pitch = pitch;
	be->stagesurf.cpp = 4;

	printf("smol2dnvda: %ux%u stretched to %ux%u by the card, staging in "
	       "%s\n", w, h, be->mode.hdisplay, be->mode.vdisplay,
	       (domain & NOUVEAU_GEM_DOMAIN_GART) ? "GART" : "VRAM");
	return 0;
}

struct smol2d_tex *smol2d_getbackbuffer(void *backend_cntx)
{
	struct nvda_backend *be = backend_cntx;

	return be ? &be->back.tex : NULL;
}

/*
 * The palette, as the 32bpp pixels the staging buffer holds.
 *
 * Host byte order, which on this machine means big endian, and that is
 * correct rather than lucky: smolnvda measured the 3D engine writing
 * A8R8G8B8 as a native dword, and the scan-out format is chosen to match the
 * host too.  So one native uint32_t per entry and no swapping anywhere.
 */
int smol2d_setpalette(void *backend_cntx, const struct smol2d_palette *palette)
{
	struct nvda_backend *be = backend_cntx;
	unsigned int i;

	if (!be || !palette)
		return -EINVAL;

	for (i = 0; i < 256; i++)
		be->lut[i] = smol2d_argb8888(0xff, palette->colours[i].r,
					     palette->colours[i].g,
					     palette->colours[i].b);
	return 0;
}

/* Only the backbuffer, which present() reads whole every frame */
uint8_t *smol2d_tex_map(void *backend_cntx, struct smol2d_tex *tex,
			unsigned int *stride)
{
	struct nvda_backend *be = backend_cntx;
	struct nvda_tex *t = (struct nvda_tex *)tex;

	if (!be || t != &be->back || !t->pixels || !stride)
		return NULL;
	*stride = t->tex.w;
	return t->pixels;
}

int smol2d_tex_touch(void *backend_cntx, struct smol2d_tex *tex,
		     const struct smol2d_rect *rect)
{
	struct nvda_backend *be = backend_cntx;

	if (!be || !rect)
		return -EINVAL;
	return tex == &be->back.tex ? 0 : -ENOSYS;
}

int smol2d_tex_load(void *backend_cntx, struct smol2d_tex *tex,
		    const uint8_t *pixels)
{
	struct nvda_backend *be = backend_cntx;
	struct nvda_tex *t = (struct nvda_tex *)tex;

	if (!be || !t || !pixels)
		return -EINVAL;
	if (t != &be->back || !t->pixels)
		return -ENOSYS;	/* only the backbuffer exists here */

	if (pixels != t->pixels)
		memcpy(t->pixels, pixels, (size_t)t->tex.w * t->tex.h);
	return 0;
}

/*
 * Write the scan-out buffer out as a PPM.
 *
 * The *scan-out* buffer, on purpose, which is the difference between this and
 * the game's own --shot: that dumps the indexed frame the game drew, through
 * the palette, on the CPU - a picture of what the program intended.  This
 * reads back the pixels the card actually wrote and the CRTC is actually
 * displaying, so it shows the stretch, the filtering, and anything the engine
 * got wrong.
 */
static void write_shot(struct nvda_backend *be, unsigned int which,
		       const char *path)
{
	unsigned int w = be->mode.hdisplay, h = be->mode.vdisplay;
	unsigned int stride = be->scan[which].dmcb.pitch / 4;
	const uint32_t *px = be->scan[which].mapped;
	unsigned int x, y;
	uint8_t *row;
	FILE *f;

	row = malloc((size_t)w * 3);
	if (!row)
		return;

	f = fopen(path, "wb");
	if (!f) {
		free(row);
		return;
	}
	fprintf(f, "P6\n%u %u\n255\n", w, h);

	smolnvda_bo_cpu_prep(&be->nv, &be->scanbo[which], false);
	for (y = 0; y < h; y++) {
		for (x = 0; x < w; x++) {
			uint32_t p = px[(size_t)y * stride + x];

			row[x * 3 + 0] = (uint8_t)(p >> 16);
			row[x * 3 + 1] = (uint8_t)(p >> 8);
			row[x * 3 + 2] = (uint8_t)p;
		}
		fwrite(row, 3, w, f);
	}
	smolnvda_bo_cpu_fini(&be->nv, &be->scanbo[which]);

	fclose(f);
	free(row);
	printf("smol2dnvda: wrote %s - %ux%u, as the card left it\n",
	       path, w, h);
}

/*
 * Is the card's output the stretch we asked for?
 *
 * SMOL2D_NVDA_CHECK=1 turns this on, and it is the only thing here that can
 * tell a working blit from a plausible-looking one.  A game that runs at a
 * higher frame rate and shows *something* proves the engine is fast, not that
 * it is right; this reads the scan-out buffer back and compares every pixel
 * against where it should have come from.
 *
 * The reference mirrors the hardware's own arithmetic rather than a tidier
 * equivalent: du/dx is (sw << 20) / dw, and the source column is
 * (x * du) >> 20.  Writing it as x * sw / dw would be a different rounding
 * and would report mismatches that are the test's fault.  Point sampling is
 * forced while checking, because bilinear has no exact expected answer.
 */
static void verify_frame(struct nvda_backend *be, unsigned int which)
{
	const uint8_t *src = be->back.pixels;
	unsigned int sw = be->back.tex.w, sh = be->back.tex.h;
	unsigned int dw = be->mode.hdisplay, dh = be->mode.vdisplay;
	uint32_t du = ((uint32_t)sw << 20) / dw;
	uint32_t dv = ((uint32_t)sh << 20) / dh;
	unsigned int stride = be->scan[which].dmcb.pitch / 4;
	const uint32_t *got = be->scan[which].mapped;
	unsigned int x, y, bad = 0;

	smolnvda_bo_cpu_prep(&be->nv, &be->scanbo[which], false);

	for (y = 0; y < dh; y++) {
		unsigned int sy = (unsigned int)(((uint64_t)y * dv) >> 20);
		const uint8_t *row = src + (size_t)sy * sw;

		for (x = 0; x < dw; x++) {
			unsigned int sx = (unsigned int)(((uint64_t)x * du) >> 20);
			uint32_t want = be->lut[row[sx]];

			if (got[(size_t)y * stride + x] != want) {
				if (be->wrong == 0 && bad < 6)
					printf("smol2dnvda: check (%u,%u): got "
					       "0x%08x want 0x%08x (source "
					       "%u,%u)\n", x, y,
					       got[(size_t)y * stride + x],
					       want, sx, sy);
				bad++;
			}
		}
	}
	smolnvda_bo_cpu_fini(&be->nv, &be->scanbo[which]);

	be->checked += (unsigned long)dw * dh;
	be->wrong += bad;
}

/*
 * Put the frame on the screen.
 *
 * Three steps, and which processor does each is the whole design:
 *
 *   1. the CPU expands the palette into the staging buffer, at the game's
 *      size - the only per-pixel work it does
 *   2. the card scales that onto the back scan-out buffer, filtered
 *   3. KMS flips to it
 *
 * The first modeset has to be a SETCRTC; after that a page flip is enough and
 * is also what waits for vblank, so there is no tearing and no busy loop.
 */
int smol2d_present(void *backend_cntx)
{
	struct nvda_backend *be = backend_cntx;
	unsigned int back;
	int ret;

	if (!be || !be->back.pixels || !be->stage.map)
		return -EINVAL;

	back = (be->front + 1) % be->nscan;

	/* the buffer about to be drawn may still be on screen until then */
	flip_wait(be);

	smol2d_c8_expand32(be->stage.map, be->stagepitch, be->back.pixels,
			   be->back.tex.w, be->back.tex.w, be->back.tex.h,
			   be->lut);

	ret = smolnvda_blit_scaled(&be->nv, &be->stagesurf, &be->scansurf[back],
				   0, 0, be->mode.hdisplay, be->mode.vdisplay,
				   be->check ? SMOLNVDA_BLIT_POINT :
					       SMOLNVDA_BLIT_BILINEAR);
	if (ret)
		return ret;
	ret = smolnvda_kick(&be->nv);
	if (ret)
		return ret;

	if (be->check)
		verify_frame(be, back);

	be->frame++;
	if (be->shot && be->frame >= be->shot_at &&
	    (be->shot_every ? !((be->frame - be->shot_at) % be->shot_every)
			    : be->frame == be->shot_at)) {
		char path[256];

		if (be->shot_every)
			snprintf(path, sizeof(path), "%s.%04u.ppm",
				 be->shot, be->frame);
		else
			snprintf(path, sizeof(path), "%s", be->shot);
		write_shot(be, back, path);
	}

	if (!be->modeset_done) {
		ret = smoldrm_attachdumbbuffertocrtc(&be->scan[back],
						     be->conn_id, be->crtc_id,
						     &be->mode);
		if (ret) {
			printf("smol2dnvda: the modeset was refused "
			       "(%ux%u on crtc %u)\n", be->mode.hdisplay,
			       be->mode.vdisplay, be->crtc_id);
			return ret;
		}
		be->modeset_done = true;
	} else if (be->nscan > 1) {
		/*
		 * The flip lands on the next vblank and says so with an event,
		 * which the next present waits for. EBUSY is a dropped frame
		 * rather than a reason to stop.
		 */
		ret = smoldrm_pageflip_event(be->card, be->crtc_id,
					     be->scan[back].fbid, 0);
		if (ret && errno != EBUSY)
			return ret;
		if (ret) {
			be->dropped++;
			return 0;	/* keep the same front buffer */
		}
		be->flipping = true;
	}

	be->front = back;
	return 0;
}

uint64_t smol2d_getticks(void *backend_cntx)
{
	struct nvda_backend *be = backend_cntx;

	return be ? now_ms() - be->t0_ms : 0;
}

int smol2d_getkey(void *backend_cntx, enum smol2d_key *key, int *down)
{
	struct nvda_backend *be = backend_cntx;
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
	*key = smol2d_code_key(got.code);
	*down = got.state != SMOLINPUT_RELEASED;
	return 1;
}

int smol2d_waitkey(void *backend_cntx, unsigned int timeout)
{
	struct nvda_backend *be = backend_cntx;
	struct smolinput_key got = { 0 };
	int ret;

	if (!be)
		return -1;
	if (!be->haskeyboard)
		return 0;

	ret = smolinput_waitkey(&be->keyboard, &got, (int)timeout);
	if (ret <= 0)
		return ret;

	/* only a press counts, as on the drm backend */
	return got.state == SMOLINPUT_PRESSED;
}

/*
 * Events: the keyboard's keys with their codes, and what each says (with
 * Shift if it is held). No pointer here yet, no resizing a mode that is
 * the display's, and no sound until smolalsa is in.
 */
int smol2d_getevent(void *backend_cntx, struct smol2d_event *event)
{
	struct nvda_backend *be = backend_cntx;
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
	struct nvda_backend *be = backend_cntx;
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

void smol2d_close(void *backend_cntx)
{
	struct nvda_backend *be = backend_cntx;
	unsigned int i;

	if (!be)
		return;

	if (be->dropped)
		printf("smol2dnvda: %lu frame(s) dropped by a busy flip\n",
		       be->dropped);

	if (be->checked)
		printf("smol2dnvda: %s - %lu of %lu scanned-out pixels "
		       "disagreed with the arithmetic\n",
		       be->wrong ? "FAIL" : "PASS", be->wrong, be->checked);

	if (be->haskeyboard)
		smolinput_close(&be->keyboard);

	flip_wait(be);

	if (be->nvopen) {
		if (be->stage.handle)
			smolnvda_bo_free(&be->nv, &be->stage);
		for (i = 0; i < be->nscan; i++)
			smolnvda_bo_free(&be->nv, &be->scanbo[i]);
	}

	/* Put the console back, or the screen keeps our last frame. */
	if (be->modeset_done)
		smoldrm_resetcrtc(be->card, be->crtc_id);

	for (i = 0; i < be->nscan; i++)
		smoldrm_cleanupdumbbuffer(&be->scan[i]);

	if (be->nvopen)
		smolnvda_close(&be->nv);
	if (be->card >= 0)
		smoldrm_close(be->card);

	free(be->back.pixels);
	free(be);
}

/* ------------------------------------------------------------------ */
/* The drawing library, which this backend does not implement          */
/* ------------------------------------------------------------------ */

/*
 * A program that wants smol2d to draw for it - sprites, fills, pipelines -
 * wants the DRM backend, which does all of it in software and through libge.
 * This one is for a program that renders its own frames and needs them
 * stretched onto a screen, so these exist to make the link succeed and to say
 * so at the call rather than at build time.
 */
int smol2d_setclip(void *c, const struct smol2d_rect *r) { return -ENOSYS; }
int smol2d_setmask(void *c, const struct smol2d_mask *m) { return -ENOSYS; }
int smol2d_mask_create(void *c, struct smol2d_mask **m, unsigned int w,
		       unsigned int h) { return -ENOSYS; }
void smol2d_mask_destroy(void *c, struct smol2d_mask *m) { }
int smol2d_tex_create(void *c, struct smol2d_tex **t, unsigned int w,
		      unsigned int h) { return -ENOSYS; }
void smol2d_tex_destroy(void *c, struct smol2d_tex *t) { }
int smol2d_tex_clear(void *c, struct smol2d_tex *t,
		     const struct smol2d_colour *col) { return -ENOSYS; }
int smol2d_tex_setkey(void *c, struct smol2d_tex *t, int key) { return -ENOSYS; }
int smol2d_tex_renderto(void *c, struct smol2d_tex *t,
			struct smol2d_drawlist *d) { return -ENOSYS; }
int smol2d_setrotation(void *c, unsigned int degrees)
{
	return degrees ? -ENOSYS : 0;
}
int smol2d_park(void *c) { return c ? 0 : -EINVAL; }
int smol2d_setframerate(void *c, unsigned int fps) { return -ENOSYS; }
int smol2d_pipeline_create(void *c, const struct smol2d_op *ops,
			   unsigned int nops, struct smol2d_pipeline **p)
{
	return -ENOSYS;
}
struct smol2d_op *smol2d_pipeline_params(struct smol2d_pipeline *p,
					 unsigned int op) { return NULL; }
int smol2d_pipeline_run(void *c, struct smol2d_pipeline *p) { return -ENOSYS; }
void smol2d_pipeline_destroy(void *c, struct smol2d_pipeline *p) { }
