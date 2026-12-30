/* Internal to the DRM backend: what its source files share */
#ifndef SMOL2DDRM_BACKEND_H
#define SMOL2DDRM_BACKEND_H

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
#include <drm/drm_fourcc.h>
#include <linux/dma-buf.h>
#include <smolinput.h>

#include <smol2d.h>

#ifdef SMOL2D_HAVE_VEU
#include "veu.h"
#endif

#ifdef SMOL2D_HAVE_SMOLBUS
#include <smolbus.h>
#endif

#ifdef SMOL2D_HAVE_GE
#include <libge.h>
#endif


/*
 * Scan-out buffers: this many when the display is ours, up to this many when
 * another process owns it and hands over a ring.
 */
#define NBUFFERS	4

/*
 * What has changed since a scan-out buffer was last written, per buffer,
 * since each was last updated a whole turn of the ring ago. present() copies
 * only these and passes them to DIRTYFB, whose limit caps the list; when it
 * fills, neighbouring rectangles are merged.
 */
#define MAXDAMAGE	DRM_MODE_FB_DIRTY_MAX_CLIPS

struct damage {
	struct smol2d_rect rects[MAXDAMAGE];
	unsigned int n;
	unsigned long area;
	bool all;
};

/*
 * A surface: the backbuffer, a texture or a scan-out buffer. One the 2D
 * engine can reach is a dumb buffer registered with it; a dumb buffer is
 * write-combining and slow for the CPU to read, so other surfaces are plain
 * memory. An imported surface is a dma-buf fd, registered with the engine by
 * the fd.
 */
struct drm_tex {
	struct smol2d_tex tex;
	uint8_t *pixels;
	unsigned int stride;
	/*
	 * The format of this buffer, which can differ from the session's: an
	 * imported surface has its owner's format, and a C8 session without an
	 * indexed plane scans out in RGB565 or XRGB8888. 0 means the session's.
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
	 * Whether the display is ours (DRM master, modeset, flipping). If not,
	 * present() draws into the owner's surfaces and the card, if open, is
	 * only for allocating surfaces the engine can reach.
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
	 * Which scan-out buffer is on screen, and whether flipping is off (by
	 * request, or because the driver refused a flip): then every frame is
	 * drawn into the buffer on screen.
	 */
	unsigned int front;
	bool noflip;
	bool novblank;
	bool verbose;
	/* a flip has been asked for and its completion event not yet read */
	bool flipping;
	/*
	 * emulated: a C8 session that never uses an indexed scan-out buffer.
	 * packed: the same, but the frame is sent as SMOL2D_C8P_MAGIC indices
	 * for the host to expand; scale is the host's magnification and
	 * packed_len the size of the last frame. Both have cs == C8.
	 */
	bool emulated;
	bool packed;
	unsigned int scale;
	size_t packed_len;
#ifdef SMOL2D_HAVE_SMOLBUS
	/*
	 * With a ring, the bus topics for saying a buffer is finished (show)
	 * and for hearing which one is on the panel (panel).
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
	 * Bits a pixel of the scan-out buffers. For C8: 8 when the CRTC's CLUT
	 * holds the palette, 16 or 32 when present() applies lut16 or lut32.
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

	/* getkey() reports nothing without a keyboard */
	struct smolinput_keyboard keyboard;
	bool haskeyboard;

	/*
	 * scaling: the backbuffer is smaller than the display and stretched by
	 * present(). The VEU reads a palette-expanded copy from stage and
	 * writes to the scan-out buffers by physical address.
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


/* The fourcc as DRM spells it, for a message */
#define FOURCC_ARGS(_f) (char)((_f) & 0xff), (char)(((_f) >> 8) & 0xff), \
			(char)(((_f) >> 16) & 0xff), (char)(((_f) >> 24) & 0xff)
#define SMOL2D_SEAT_PATH_MAX	128

/* smol2ddrm.c */
const char *smol2ddrm_csname(enum smol2d_colourspace cs);
uint32_t smol2ddrm_csfourcc(enum smol2d_colourspace cs);
uint8_t smol2ddrm_surfacebpp(enum smol2d_colourspace cs, uint32_t fourcc);
const char *smol2ddrm_findcard(char *buf, size_t len);
struct drm_backend *smol2ddrm_backend_new(enum smol2d_colourspace cs);
int smol2ddrm_backend_finish(struct drm_backend *be, void **backend_cntx);
void smol2ddrm_backend_destroy(struct drm_backend *be);
void smol2ddrm_tex_reset(struct drm_tex *t, unsigned int width, unsigned int height);
int smol2ddrm_tex_init(struct drm_backend *be, struct drm_tex *t,
		       unsigned int width, unsigned int height);
void smol2ddrm_tex_release(struct drm_backend *be, struct drm_tex *t);
void smol2ddrm_damage_all(struct drm_backend *be);
void smol2ddrm_sw_fill(const struct drm_backend *be, struct drm_tex *dst,
		       int x, int y, unsigned int w, unsigned int h,
		       uint32_t pixel, const struct smol2d_mask *mask);
void smol2ddrm_sw_blit(const struct drm_backend *be, struct drm_tex *dst,
		       const struct drm_tex *src, const struct smol2d_rect *from,
		       int x, int y, int key, unsigned int flip,
		       enum smol2d_rop rop, const struct smol2d_mask *mask);

/* surface.c: drawing into surfaces somebody else scans out */
bool smol2ddrm_surface_wanted(void);
int smol2ddrm_surface_init_env(void **backend_cntx, enum smol2d_colourspace cs);
void smol2ddrm_surface_sync(const struct drm_tex *t, uint64_t flags);
#ifdef SMOL2D_HAVE_SMOLBUS
void smol2ddrm_ring_open(struct drm_backend *be);
int smol2ddrm_ring_live(struct drm_backend *be);
void smol2ddrm_ring_wait(struct drm_backend *be, unsigned int next);
void smol2ddrm_ring_show(struct drm_backend *be, unsigned int index);
void smol2ddrm_ring_close(struct drm_backend *be);
#else
static inline void smol2ddrm_ring_open(struct drm_backend *be) { (void) be; }
static inline int smol2ddrm_ring_live(struct drm_backend *be) { (void) be; return 0; }
static inline void smol2ddrm_ring_wait(struct drm_backend *be, unsigned int next)
{
	(void) be;
	(void) next;
}
static inline void smol2ddrm_ring_show(struct drm_backend *be, unsigned int index)
{
	(void) be;
	(void) index;
}
static inline void smol2ddrm_ring_close(struct drm_backend *be) { (void) be; }
#endif

/* scale.c: a backbuffer smaller than the display */
int smol2ddrm_present_scaled(struct drm_backend *be, struct drm_tex *out,
			     const struct drm_tex *frame);
#ifdef SMOL2D_HAVE_VEU
void smol2ddrm_veu_teardown(struct drm_backend *be);
#else
static inline void smol2ddrm_veu_teardown(struct drm_backend *be) { (void) be; }
#endif

/* ge.c: the SigmaStar 2D engine */
#ifdef SMOL2D_HAVE_GE
/*
 * GE ops batched into one job (one ioctl) for a single source and
 * destination. Flushed when full, when the surfaces change, before any CPU
 * drawing (to keep the order), and at the end of the call.
 */
struct ge_batch {
	struct mstar_ge_opdata ops[MSTAR_GE_MAX_JOBS];
	unsigned int n;
	const struct drm_tex *src;
	struct drm_tex *dst;
};

static inline bool ge_active(const struct drm_backend *be)
{
	return be->hasge;
}

void smol2ddrm_ge_init(struct drm_backend *be);
const char *smol2ddrm_ge_open(struct drm_backend *be);
void smol2ddrm_ge_close(struct drm_backend *be);
void smol2ddrm_ge_freepresentjobs(struct drm_backend *be);
bool smol2ddrm_ge_register(struct drm_backend *be, struct drm_tex *t);
void smol2ddrm_ge_unregister(struct drm_backend *be, struct drm_tex *t);
bool smol2ddrm_ge_reaches(const struct drm_backend *be, const struct drm_tex *src,
			  const struct drm_tex *dst);
bool smol2ddrm_ge_usable(const struct drm_backend *be, const struct drm_tex *src,
			 const struct drm_tex *dst, unsigned int w, unsigned int h);
void smol2ddrm_ge_flush(struct drm_backend *be, struct ge_batch *batch);
void smol2ddrm_ge_fill(struct drm_backend *be, struct ge_batch *batch,
		       struct drm_tex *dst, unsigned int x, unsigned int y,
		       unsigned int w, unsigned int h,
		       const struct smol2d_colour *colour);
void smol2ddrm_ge_blit(struct drm_backend *be, struct ge_batch *batch,
		       struct drm_tex *dst, const struct drm_tex *src,
		       unsigned int sx, unsigned int sy, unsigned int x,
		       unsigned int y, unsigned int w, unsigned int h);
int smol2ddrm_ge_present(struct drm_backend *be, struct drm_tex *dst,
			 unsigned int which);
#else

struct ge_batch {
	unsigned int n;
};

static inline void smol2ddrm_ge_init(struct drm_backend *be)
{
	(void)be;
}

static inline const char *smol2ddrm_ge_open(struct drm_backend *be)
{
	(void)be;
	return "built without libge";
}

static inline void smol2ddrm_ge_close(struct drm_backend *be)
{
	(void)be;
}

static inline void smol2ddrm_ge_freepresentjobs(struct drm_backend *be)
{
	(void)be;
}

static inline bool smol2ddrm_ge_register(struct drm_backend *be, struct drm_tex *t)
{
	(void)be;
	(void)t;
	return false;
}

static inline void smol2ddrm_ge_unregister(struct drm_backend *be, struct drm_tex *t)
{
	(void)be;
	(void)t;
}

static inline bool ge_active(const struct drm_backend *be)
{
	(void)be;
	return false;
}

static inline bool smol2ddrm_ge_reaches(const struct drm_backend *be, const struct drm_tex *src,
					const struct drm_tex *dst)
{
	(void)be;
	(void)src;
	(void)dst;
	return false;
}

static inline bool smol2ddrm_ge_usable(const struct drm_backend *be, const struct drm_tex *src,
				       const struct drm_tex *dst, unsigned int w, unsigned int h)
{
	(void)be;
	(void)src;
	(void)dst;
	(void)w;
	(void)h;
	return false;
}

static inline void smol2ddrm_ge_flush(struct drm_backend *be, struct ge_batch *batch)
{
	(void)be;
	(void)batch;
}

static inline void smol2ddrm_ge_fill(struct drm_backend *be, struct ge_batch *batch,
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

static inline void smol2ddrm_ge_blit(struct drm_backend *be, struct ge_batch *batch,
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

static inline int smol2ddrm_ge_present(struct drm_backend *be, struct drm_tex *dst,
				       unsigned int which)
{
	(void)be;
	(void)dst;
	(void)which;
	return -1;
}

#endif /* SMOL2D_HAVE_GE */

#endif
