/*
 * Drawing into somebody else's surface: a dma-buf, or a ring of them, handed
 * over by whoever owns the display (SMOL2D_SURFACE_FD(S), SMOL2D_SURFACE, or
 * smol2d_init_surfaces() from code).
 */
#include "drm_backend.h"

/*
 * Somebody else's surface as a scan-out buffer of ours: mapped for the CPU
 * and, when the engine is in use, registered with it by the fd. A dma-buf
 * exported from a DRM GEM buffer maps from offset 0 for its whole size.
 */
static int surface_import(struct drm_backend *be, struct drm_tex *t,
			  const struct smol2d_surface *surface)
{
	uint32_t fourcc = surface->fourcc ? surface->fourcc : smol2ddrm_csfourcc(be->cs);
	uint8_t bpp = smol2ddrm_surfacebpp(be->cs, fourcc);
	void *mapped;

	if (surface->fd < 0 || !surface->width || !surface->height ||
	    surface->width > 0xffff || surface->height > 0xffff) {
		printf("smol2d: no surface to draw into\n");
		return -1;
	}

	if (!bpp) {
		printf("smol2d: the surface is %c%c%c%c, which a %s session cannot be presented into\n",
		       FOURCC_ARGS(fourcc), smol2ddrm_csname(be->cs));
		return -1;
	}

	if (surface->stride < surface->width * (bpp / 8)) {
		printf("smol2d: surface stride %u is short of %u pixels at %u bits\n",
		       surface->stride, surface->width, bpp);
		return -1;
	}

	smol2ddrm_tex_reset(t, surface->width, surface->height);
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
 * Bracket a CPU write into an imported dma-buf, which is mapped cached while
 * the display reads DRAM. Our own dumb buffers are write-combining and need
 * nothing. A failing ioctl is ignored.
 */
void smol2ddrm_surface_sync(const struct drm_tex *t, uint64_t flags)
{
	struct dma_buf_sync sync = { .flags = flags };

	if (t->dmabuf < 0)
		return;

	ioctl(t->dmabuf, DMA_BUF_IOCTL_SYNC, &sync);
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

	be = smol2ddrm_backend_new(cs);
	if (!be)
		return -1;

	/*
	 * The card is only for allocating dumb buffers the engine can reach,
	 * which needs no DRM master. Without it everything is in software.
	 */
	card = smol2ddrm_findcard(cardpath, sizeof(cardpath));
	be->card = open(card ? card : "/dev/dri/card0", O_RDWR | O_CLOEXEC);

	for (be->nscanout = 0; be->nscanout < nsurfaces; be->nscanout++)
		if (surface_import(be, &be->scanout[be->nscanout],
				   &surfaces[be->nscanout]))
			goto err;

	be->back = 0;

	if (nsurfaces > 1) {
		smol2ddrm_ring_open(be);

		/*
		 * With no way to say which buffer is finished nothing flips,
		 * so draw into the first buffer only.
		 */
		if (!smol2ddrm_ring_live(be)) {
			printf("smol2d: no way to say a frame is finished, so using one buffer of %u\n",
			       nsurfaces);
			while (be->nscanout > 1)
				smol2ddrm_tex_release(be, &be->scanout[--be->nscanout]);
		}
	}

	/* the frame is the surface's size; mode is only read for that */
	be->mode.hdisplay = (uint16_t)surfaces[0].width;
	be->mode.vdisplay = (uint16_t)surfaces[0].height;

	printf("smol2d: drawing into %u %ux%u %c%c%c%c surface%s somebody else is scanning out%s\n",
	       nsurfaces, surfaces[0].width, surfaces[0].height,
	       FOURCC_ARGS(surfaces[0].fourcc ? surfaces[0].fourcc : smol2ddrm_csfourcc(cs)),
	       nsurfaces == 1 ? "" : "s",
	       nsurfaces == 1 ? " (no ring, so frames will tear)" : "");

	if (smol2ddrm_backend_finish(be, backend_cntx))
		goto err;

	return 0;

err:
	smol2ddrm_backend_destroy(be);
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

bool smol2ddrm_surface_wanted(void)
{
	return getenv("SMOL2D_SURFACE_FD") || getenv("SMOL2D_SURFACE_FDS") ||
	       getenv("SMOL2D_SURFACE");
}

int smol2ddrm_surface_init_env(void **backend_cntx, enum smol2d_colourspace cs)
{
	const char *fds = getenv("SMOL2D_SURFACE_FDS");
	const char *fd = getenv("SMOL2D_SURFACE_FD");
	const char *spec = getenv("SMOL2D_SURFACE");
	struct smol2d_surface surfaces[NBUFFERS];
	unsigned int n = 0;
	char *end;

	/* an fd and a geometry are both required */
	if ((!fd && !fds) || !spec || parsesurface(spec, &surfaces[0])) {
		printf("smol2d: SMOL2D_SURFACE_FD=<fd> and SMOL2D_SURFACE=<w>x<h>:<fourcc>:<stride> go together\n");
		return -1;
	}

	/* every buffer of a ring has the same geometry */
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

#ifdef SMOL2D_HAVE_SMOLBUS
int smol2ddrm_ring_live(struct drm_backend *be)
{
	return be->onbus && be->showtopic;
}

/* The owner reports the buffer it has just put on the panel */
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
 * Join the bus and look up the two topics the owner named; the owner creates
 * them. Without SMOL2D_SURFACE_PANEL the ring is used without waiting for the
 * panel.
 */
void smol2ddrm_ring_open(struct drm_backend *be)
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
 * Wait (up to 50 ms) while the next buffer is the one on the panel, which
 * happens only when the owner falls behind.
 */
void smol2ddrm_ring_wait(struct drm_backend *be, unsigned int next)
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

/* Say which buffer is finished, so the owner flips to it */
void smol2ddrm_ring_show(struct drm_backend *be, unsigned int index)
{
	uint32_t i = index;
	if (!be->onbus)
		return;

	if (smolbus_publish(&be->bus, be->showtopic, &i, sizeof(i), 0) &&
	    !be->failedshow++)
		printf("smol2d: could not say which buffer is finished\n");
}

void smol2ddrm_ring_close(struct drm_backend *be)
{
	if (be->onbus) {
		if (be->waited)
			printf("smol2d: waited for the panel %u time%s\n",
			       be->waited, be->waited == 1 ? "" : "s");
		smolbus_close(&be->bus);
		be->onbus = false;
	}
}
#endif

/*
 * Present the current frame into the first buffer of the ring and leave the
 * panel there, before handing the screen to a program that only knows that
 * buffer (SMOL2D_SURFACE_FD).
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
