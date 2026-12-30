#include "drm_backend.h"

#include <smol2d_keys.h>

/*
 * SMOL2D_DRM_MODE (or SMOL2D_MODE) = <w>x<h>[@<hz>] picks a mode other than
 * the connector's preferred one. Without a rate the highest at that size wins.
 * Only an exact size matches; otherwise the preferred mode stays.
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

/* Fold the list to at most want entries by merging runs of neighbours */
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

/* Record the damage for every scan-out buffer */
static void damaged(struct drm_backend *be, const struct smol2d_tex *tex,
		    int x, int y, unsigned int w, unsigned int h)
{
	struct smol2d_rect rect;
	unsigned int i;

	if (tex != &be->backbuffer.tex)
		return;

	/* the same clipping the fills do */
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

		/* once the pieces add up to the screen, take the whole thing */
		if (d->area >= (unsigned long)be->backbuffer.tex.w *
			       be->backbuffer.tex.h) {
			d->all = true;
			d->n = 0;
			d->area = 0;
		}
	}
}

/* Something every buffer shows has changed (palette, rotation) */
void smol2ddrm_damage_all(struct drm_backend *be)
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

/* The software paths; C8 uses the C8 helpers */
void smol2ddrm_sw_fill(const struct drm_backend *be, struct drm_tex *dst,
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
 * A whole texture copied straight on takes the plain blit; part of a texture,
 * a flip, a raster op or a mask the general one.
 */
void smol2ddrm_sw_blit(const struct drm_backend *be, struct drm_tex *dst,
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

/* An empty source rectangle is the whole texture; any other must lie inside */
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
 * Textures are dumb buffers when the engine is in use and can reach them,
 * otherwise plain memory, which is faster for the CPU to read.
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

void smol2ddrm_tex_release(struct drm_backend *be, struct drm_tex *t)
{
	smol2ddrm_ge_unregister(be, t);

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

void smol2ddrm_tex_reset(struct drm_tex *t, unsigned int width, unsigned int height)
{
	memset(t, 0, sizeof(*t));
	t->tex.w = width;
	t->tex.h = height;
	t->key = -1;
	t->dmabuf = -1;
}

int smol2ddrm_tex_init(struct drm_backend *be, struct drm_tex *t,
		       unsigned int width, unsigned int height)
{
	/* the dumb buffer limit; also keeps the stride arithmetic in range */
	if (!width || !height || width > 0xffff || height > 0xffff)
		return -1;

	smol2ddrm_tex_reset(t, width, height);

	if (ge_active(be) && !tex_dumb(be, t)) {
		if (smol2ddrm_ge_register(be, t))
			return 0;

		/* the engine cannot reach it: use plain memory */
		smol2ddrm_tex_release(be, t);
	}

	t->stride = width * be->bpp;
	t->pixels = calloc(t->stride, height);
	if (!t->pixels)
		return -1;

	return 0;
}

const char *smol2ddrm_csname(enum smol2d_colourspace cs)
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

uint32_t smol2ddrm_csfourcc(enum smol2d_colourspace cs)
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
 * Whether present() can convert a session in cs to a surface in fourcc, and
 * the surface's bits a pixel if so (0 if not). XRGB8888 is accepted for
 * ARGB8888 sessions: the unused byte gets 0xff or the app's own alpha.
 */
uint8_t smol2ddrm_surfacebpp(enum smol2d_colourspace cs, uint32_t fourcc)
{
	switch (fourcc) {
	case DRM_FORMAT_C8:
		return cs == SMOL2D_CS_C8 ? 8 : 0;
	case DRM_FORMAT_RGB565:
		return cs == SMOL2D_CS_C8 || cs == SMOL2D_CS_RGB565 ? 16 : 0;
	case DRM_FORMAT_ARGB8888:
	case DRM_FORMAT_XRGB8888:
		/* C8 and RGB565 are converted, opaque */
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
 * A scan-out buffer: a dumb buffer with a framebuffer added by fourcc. The
 * legacy bpp/depth pair cannot express 16 bit formats with alpha, and depth
 * 24 at 32 bits means XRGB8888, which the SigmaStar GOP does not have.
 */
static int scanout_init(struct drm_backend *be, struct drm_tex *t,
			uint8_t bpp, uint32_t fourcc)
{
	struct drm_mode_fb_cmd2 fbcmd = { 0 };

	smol2ddrm_tex_reset(t, be->mode.hdisplay, be->mode.vdisplay);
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
	/* the dumb buffer may exist even when ADDFB failed */
	smoldrm_cleanupdumbbuffer(&t->buffer);
	memset(&t->buffer, 0, sizeof(t->buffer));
	return -1;
}

static int scanout_create(struct drm_backend *be)
{
	uint32_t fourcc = smol2ddrm_csfourcc(be->cs);
	unsigned int i;

	be->scanoutbpp = (uint8_t)(be->bpp * 8);

	if (be->cs == SMOL2D_CS_C8) {
		/*
		 * C8 if the display has it, else RGB565 or XRGB8888 with the
		 * palette applied by present(). Each candidate is tried with a
		 * modeset, not just ADDFB: some drivers (nouveau nv04) accept a
		 * C8 framebuffer at ADDFB and then refuse to scan it out.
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

			smol2ddrm_tex_release(be, &be->scanout[0]);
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
 * SMOL_SEAT names the session's seat (smolutils): a directory of the device
 * nodes the user may open, named as in /dev. Without one /dev is used.
 */
#define SMOL2D_SEAT_ENV		"SMOL_SEAT"

/* The path of name on the seat, if it is there and accessible */
static const char *seatnode(char *buf, size_t len, const char *name)
{
	const char *seat = getenv(SMOL2D_SEAT_ENV);
	int n;

	/* set but empty counts as unset */
	if (!seat || !seat[0])
		return NULL;

	n = snprintf(buf, len, "%s/%s", seat, name);
	if (n < 0 || (size_t)n >= len)
		return NULL;

	if (access(buf, R_OK | W_OK))
		return NULL;

	return buf;
}

/* SMOL2D_DRM_CARD, else the seat's first card, else NULL (the default) */
const char *smol2ddrm_findcard(char *buf, size_t len)
{
	const char *path = getenv("SMOL2D_DRM_CARD");
	unsigned int i;

	if (path && path[0])
		return path;

	for (i = 0; i < 4; i++) {
		char name[16];

		snprintf(name, sizeof(name), "card%u", i);
		if (seatnode(buf, len, name))
			return buf;
	}

	return NULL;
}

/*
 * The best keyboard on the seat, scored by smolinput, whose own search walks
 * /dev/input, which a seated session cannot open.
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
 * SMOL2D_KEYBOARD, else the seat's best keyboard, else smolinput's pick from
 * /dev/input. No keyboard is not an error.
 */
static void openkeyboard(struct drm_backend *be)
{
	char seat[SMOL2D_SEAT_PATH_MAX];
	const char *path = getenv("SMOL2D_KEYBOARD");

	/* set but empty counts as unset */
	if (path && !path[0])
		path = NULL;

	if (!path)
		path = seatkeyboard(seat, sizeof(seat));

	be->haskeyboard = smolinput_open(&be->keyboard, path) == 0;

	if (be->haskeyboard)
		printf("smol2d: reading keys from %s\n", be->keyboard.name);
}

void smol2ddrm_backend_destroy(struct drm_backend *be)
{
	unsigned int i;

	if (be->haskeyboard)
		smolinput_close(&be->keyboard);

	smol2ddrm_ring_close(be);
	smol2ddrm_veu_teardown(be);
	smol2ddrm_ge_close(be);
	smol2ddrm_tex_release(be, &be->backbuffer);
	for (i = 0; i < be->nscanout; i++)
		smol2ddrm_tex_release(be, &be->scanout[i]);

	if (be->card >= 0) {
		if (be->owned)
			smoldrm_close(be->card);
		else
			close(be->card);
	}

	free(be);
}

struct drm_backend *smol2ddrm_backend_new(enum smol2d_colourspace cs)
{
	struct drm_backend *be;
	unsigned int i;

	if (!smol2d_cs_bpp(cs))
		return NULL;

	/* SMOL2D_C8=emulated|packed: what a plain C8 request becomes */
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
	smol2ddrm_ge_init(be);

	/* a grey ramp until the first smol2d_setpalette(), not all black */
	for (i = 0; i < 256; i++) {
		be->lut16[i] = smol2d_rgb565((uint8_t)i, (uint8_t)i, (uint8_t)i);
		be->lut32[i] = smol2d_argb8888(0xff, (uint8_t)i, (uint8_t)i,
					       (uint8_t)i);
	}

	return be;
}

/* Common to both init paths, once the scan-out buffers exist */
int smol2ddrm_backend_finish(struct drm_backend *be, void **backend_cntx)
{
	const char *noge;

	/* SMOL2D_ROTATE=180 for an upside-down panel; smol2d_setrotation() overrides */
	if (getenv("SMOL2D_ROTATE"))
		be->rot180 = atoi(getenv("SMOL2D_ROTATE")) == 180;

	/* packed, 640x400 and up: a half size backbuffer, doubled by the host */
	if (be->packed && be->mode.hdisplay >= 640 && be->mode.vdisplay >= 400)
		be->scale = 2;

	/*
	 * The engine is opened before the backbuffer is made, so that it is
	 * made where the engine can reach it. If the engine still cannot reach
	 * it, the engine is closed and the backbuffer is plain memory.
	 */
	noge = smol2ddrm_ge_open(be);
	if (smol2ddrm_tex_init(be, &be->backbuffer, be->mode.hdisplay / be->scale,
			       be->mode.vdisplay / be->scale))
		return -1;
	if (ge_active(be) && !smol2ddrm_ge_reaches(be, NULL, &be->backbuffer)) {
		smol2ddrm_tex_release(be, &be->backbuffer);
		smol2ddrm_ge_close(be);
		noge = "backbuffer is out of the GE's reach";
		if (smol2ddrm_tex_init(be, &be->backbuffer, be->mode.hdisplay / be->scale,
				       be->mode.vdisplay / be->scale))
			return -1;
	}
	be->backbuffer.builtin = true;

	/* no scan-out buffer holds a frame yet */
	smol2ddrm_damage_all(be);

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

	be = smol2ddrm_backend_new(cs);
	if (!be)
		return -1;

	/* nothing from smol2ddrm_findcard() is smoldrm's own default */
	be->card = smoldrm_open(smol2ddrm_findcard(cardpath, sizeof(cardpath)));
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

	/* debugging: turn off flipping or the vblank wait independently */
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

	if (smol2ddrm_backend_finish(be, backend_cntx))
		goto err;

	return 0;

err:
	smol2ddrm_backend_destroy(be);
	return -1;
}

int smol2d_init(void **backend_cntx, enum smol2d_colourspace cs)
{
	if (!backend_cntx)
		return -1;

	if (smol2ddrm_surface_wanted())
		return smol2ddrm_surface_init_env(backend_cntx, cs);

	return init_owned(backend_cntx, cs);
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
	 * True colour scan-out: present() applies the palette, so every buffer
	 * is redone, and the CRTC's CLUT is a gamma ramp left alone.
	 */
	if (be->scanoutbpp != 8) {
		smol2ddrm_damage_all(be);
		return 0;
	}

	/* only the display's owner loads the CLUT */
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
	smol2ddrm_damage_all(be);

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

	if (smol2ddrm_tex_init(be, drmtex, width, height)) {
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

	smol2ddrm_tex_release(be, drmtex);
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

	/* a whole unpadded C8 surface is one memset */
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

	/* the damage is the whole rectangle, masked or not */
	damaged(be, tex, x, y, w, h);

	/* the engine has no mask; a masked clear is the CPU's */
	if (!be->mask && smol2ddrm_ge_usable(be, NULL, drmtex, w, h)) {
		smol2ddrm_ge_fill(be, &batch, drmtex, (unsigned int)x, (unsigned int)y, w, h,
				  colour);
		smol2ddrm_ge_flush(be, &batch);
		return 0;
	}

	smol2ddrm_sw_fill(be, drmtex, x, y, w, h, pixel, be->mask);

	return 0;
}

int smol2d_tex_setkey(void *backend_cntx, struct smol2d_tex *tex, int key)
{
	struct drm_backend *be = backend_cntx;
	struct drm_tex *drmtex = (struct drm_tex *)tex;

	if (!be || !drmtex)
		return -1;

	/* the key has to fit in a pixel */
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

		/* clip to the destination; this is also the damage */
		x = sprite->x;
		y = sprite->y;
		w = from.w;
		h = from.h;
		if (!smol2d_rect_clip(&x, &y, &w, &h, drmtex->tex.w, drmtex->tex.h))
			continue;

		damaged(be, tex, x, y, w, h);

		if (!sprite->flip && smol2ddrm_ge_reaches(be, src, drmtex)) {
			smol2ddrm_ge_blit(be, &batch, drmtex, src,
					  (unsigned int)(from.x + (x - sprite->x)),
					  (unsigned int)(from.y + (y - sprite->y)),
					  (unsigned int)x, (unsigned int)y, w, h);
			continue;
		}

		smol2ddrm_ge_flush(be, &batch);
		smol2ddrm_sw_blit(be, drmtex, src, &from, sprite->x, sprite->y, src->key,
				  sprite->flip, SMOL2D_ROP_COPY, NULL);
	}

	smol2ddrm_ge_flush(be, &batch);

	return 0;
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

	/* a repeat counts as down */
	*key = smol2d_code_key(got.code);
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

	/* only a press counts, not a release */
	return got.state == SMOLINPUT_PRESSED;
}

/* Keyboard events only: no pointer, resizing or audio in this backend */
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
 * A pipeline: a copy of the op list plus what is resolved once at creation
 * (each op's destination, and a blit's source and source rectangle).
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

		/* the damage is the whole rectangle, masked or keyed or not */
		damaged(be, op->dst, x, y, w, h);

		if (op->type == SMOL2D_OP_FILL) {
			/* the engine has no mask; a masked fill is the CPU's */
			if (!op->mask && smol2ddrm_ge_usable(be, NULL, dst, w, h)) {
				smol2ddrm_ge_fill(be, &batch, dst, (unsigned int)x,
						  (unsigned int)y, w, h, &op->fill.colour);
				continue;
			}

			smol2ddrm_ge_flush(be, &batch);
			smol2ddrm_sw_fill(be, dst, x, y, w, h,
					  smol2d_colour_pixel(be->cs, &op->fill.colour),
					  op->mask);
			continue;
		}

		/* the engine only does an unflipped, unmasked COPY blit */
		if (!op->mask && !op->blit.flip && op->rop == SMOL2D_ROP_COPY &&
		    smol2ddrm_ge_reaches(be, ready->src, dst)) {
			smol2ddrm_ge_blit(be, &batch, dst, ready->src,
					  (unsigned int)(ready->from.x + (x - op->blit.x)),
					  (unsigned int)(ready->from.y + (y - op->blit.y)),
					  (unsigned int)x, (unsigned int)y, w, h);
			continue;
		}

		smol2ddrm_ge_flush(be, &batch);
		smol2ddrm_sw_blit(be, dst, ready->src, &ready->from, op->blit.x, op->blit.y,
				  ready->src->key, op->blit.flip, op->rop, op->mask);
	}

	smol2ddrm_ge_flush(be, &batch);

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

/*
 * Flipping: an owned display is page flipped here; with a ring from another
 * process the finished buffer is handed to the owner; a single surface needs
 * nothing. A page flip already waits for the blank, so it is requested
 * without a vblank wait first, which would halve the frame rate.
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
 * Wait for the previous flip to complete: the buffer it replaced may still be
 * scanned out until then, and it takes the next frame.
 */
static void flip_wait(struct drm_backend *be)
{
	while (be->flipping) {
		char buf[256];
		ssize_t n = read(be->card, buf, sizeof(buf));
		ssize_t at = 0;

		if (n < 0 && errno == EINTR)
			continue;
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

/* A page flip with a completion event, read by flip_wait() */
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
			smol2ddrm_ring_show(be, index);
		return 0;
	}

	/* the frame was drawn into the buffer on screen */
	if (be->noflip)
		return 0;

	if (pageflip(be, out->buffer.fbid)) {
		if (!be->novblank)
			smoldrm_waitforvblank(be->card);

		if (pageflip(be, out->buffer.fbid)) {
			/* no flipping: modeset this frame, draw on screen from now on */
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

/* The whole frame onto a scan-out buffer, rotated if set */
static void present_whole(struct drm_backend *be, struct drm_tex *out,
			  const struct drm_tex *frame)
{
	if (be->cs == SMOL2D_CS_C8) {
		smol2ddrm_surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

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
		smol2ddrm_surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
	} else if (!smol2ddrm_ge_reaches(be, frame, out) || smol2ddrm_ge_present(be, out, be->back)) {
		/* no engine, or it refused; the engine converts formats itself */
		smol2ddrm_surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);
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
		smol2ddrm_surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
	}
}

/* Copy only the damaged rectangles (CPU, unrotated) */
static void present_rects(struct drm_backend *be, struct drm_tex *out,
			  const struct drm_tex *frame, const struct damage *d)
{
	unsigned int i;

	smol2ddrm_surface_sync(out, DMA_BUF_SYNC_START | DMA_BUF_SYNC_WRITE);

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

	smol2ddrm_surface_sync(out, DMA_BUF_SYNC_END | DMA_BUF_SYNC_WRITE);
}

/*
 * The packed frame: a header with one rectangle bounding this buffer's
 * damage, the palette, then the rectangle's indices.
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
 * SMOL2D_STAMP=1: a 16 bit frame counter in the top left corner of every
 * frame, as 16 blocks of 8x8 pixels (white = 1, most significant first).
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
 * Pass the damage to the kernel (DIRTYFB) for drivers that copy the
 * framebuffer. After the first failure it is not tried again. Only for a
 * framebuffer this backend owns.
 */
static void hint(struct drm_backend *be, const struct drm_tex *out,
		 const struct damage *d)
{
	struct drm_clip_rect clips[MAXDAMAGE];
	unsigned int i, n;

	if (!be->owned || be->nodirty || (!d->n && !d->all))
		return;

	/* packed: the rows the payload occupies */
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
		smol2ddrm_ring_wait(be, be->back);

	/* SMOL2D_STAMP: every 5 s, time spent drawing, waiting and copying */
	static uint64_t last, t_stat;
	static double sum_draw, sum_wait, sum_copy, max_draw, max_wait, max_copy;
	static unsigned int n, slow, slow_wait;
	uint64_t ta = now_ns(), tb, tc;

	/* nor into the one the last flip is taking off the panel */
	flip_wait(be);
	tb = now_ns();

	/* no damage means the buffer already holds the frame; still flip */
	if (be->packed)
		present_packed(be, out, frame, d);
	else if (be->scaling)
		smol2ddrm_present_scaled(be, out, frame);
	else if (d->all || be->rot180 || smol2ddrm_ge_reaches(be, frame, out))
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

void smol2d_close(void *backend_cntx)
{
	if (!backend_cntx)
		return;

	smol2ddrm_backend_destroy(backend_cntx);
}
