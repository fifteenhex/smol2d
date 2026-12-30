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
