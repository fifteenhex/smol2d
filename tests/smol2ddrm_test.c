/*
 * Self-test for the DRM backend drawing into a surface it does not own: a
 * memfd stands in for the owner's dma-buf, since it maps the same way and
 * needs no card, and what present() leaves in it is compared against the
 * same drawing done by hand with the header's helpers. The card is left to
 * open or not; on a host where it does not, this is the software path, which
 * is the path that runs without the engine on the device too. Exits 0 when
 * everything is as it should be.
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <drm/drm_fourcc.h>

#include <smol2d.h>

static unsigned int failures;

#define check(cond) do {							\
	if (!(cond)) {								\
		printf("%s:%d: %s\n", __FILE__, __LINE__, #cond);		\
		failures++;							\
	}									\
} while (0)

#define W	64
#define H	48
#define PAD	16	/* pixels of padding past each row of the surface */
#define TEX	8

/* The owner's buffer: a memfd, mapped by us as the owner would see it */
struct owner {
	int fd;
	unsigned int stride;
	size_t size;
	uint8_t *pixels;
};

static int owner_create(struct owner *o, unsigned int bpp)
{
	o->stride = (W + PAD) * bpp;
	o->size = (size_t)o->stride * H;

	o->fd = memfd_create("smol2d-surface", 0);
	if (o->fd < 0 || ftruncate(o->fd, (off_t)o->size))
		return -1;

	o->pixels = mmap(NULL, o->size, PROT_READ | PROT_WRITE, MAP_SHARED, o->fd, 0);
	return o->pixels == MAP_FAILED ? -1 : 0;
}

static void owner_destroy(struct owner *o)
{
	munmap(o->pixels, o->size);
	close(o->fd);
}

/* A texture with every other pixel the key, in a diagonal */
static void maketex(uint8_t *pixels, unsigned int bpp, uint32_t value)
{
	unsigned int x, y;

	for (y = 0; y < TEX; y++)
		for (x = 0; x < TEX; x++)
			smol2d_px_put(pixels + ((size_t)y * TEX + x) * bpp, bpp,
				      (x + y) & 1 ? 0 : value);
}

/*
 * The frame every case draws, both through the backend and by hand: a clear,
 * a fill through a pipeline, a keyed sprite hanging off the corner. In a
 * colourspace with alpha the clear is to nothing and the bar is half there,
 * as an overlay's would be; the sprite is opaque and the key still 0.
 */
static const struct smol2d_colour sky = { .chunky = { .r = 0x10, .g = 0x20, .b = 0x50 } };
static const struct smol2d_colour bar = { .chunky = { .r = 0xf0, .g = 0xc0, .b = 0x20 } };
static const struct smol2d_colour dot = { .chunky = { .r = 0xff, .g = 0xff, .b = 0xff } };
static const struct smol2d_colour none = SMOL2D_COLOUR_NONE;
static const struct smol2d_colour halfbar = {
	.chunky = { .r = 0xf0, .g = 0xc0, .b = 0x20 },
	.transparency = 0x7f,
};
static const struct smol2d_colour isky = { .indexed = { .index = 1 } };
static const struct smol2d_colour ibar = { .indexed = { .index = 2 } };
static const struct smol2d_colour idot = { .indexed = { .index = 3 } };

static const struct smol2d_colour *skyfor(enum smol2d_colourspace cs)
{
	if (cs == SMOL2D_CS_C8)
		return &isky;
	return smol2d_cs_hasalpha(cs) ? &none : &sky;
}

static const struct smol2d_colour *barfor(enum smol2d_colourspace cs)
{
	if (cs == SMOL2D_CS_C8)
		return &ibar;
	return smol2d_cs_hasalpha(cs) ? &halfbar : &bar;
}

static int drawframe(void *be, enum smol2d_colourspace cs)
{
	const struct smol2d_colour *csky = skyfor(cs);
	const struct smol2d_colour *cbar = barfor(cs);
	const struct smol2d_colour *cdot = cs == SMOL2D_CS_C8 ? &idot : &dot;
	struct smol2d_tex *backbuffer = smol2d_getbackbuffer(be);
	struct smol2d_tex *tex;
	struct smol2d_sprite sprite = { 0 };
	struct smol2d_sprite *list[1] = { &sprite };
	struct smol2d_drawlist drawlist = { .sprites = list, .nsprites = 1 };
	struct smol2d_op op = { 0 };
	struct smol2d_pipeline *pipeline;
	uint8_t pixels[TEX * TEX * 4];
	int ret = 0;

	if (!backbuffer || backbuffer->w != W || backbuffer->h != H)
		return -1;

	if (smol2d_tex_create(be, &tex, TEX, TEX))
		return -1;

	maketex(pixels, smol2d_cs_bpp(cs), smol2d_colour_pixel(cs, cdot));
	ret |= smol2d_tex_load(be, tex, pixels);
	ret |= smol2d_tex_setkey(be, tex, 0);

	op.type = SMOL2D_OP_FILL;
	op.dst = backbuffer;
	op.fill.rect.x = 10;
	op.fill.rect.y = 5;
	op.fill.rect.w = 20;
	op.fill.rect.h = 12;
	op.fill.colour = *cbar;
	if (smol2d_pipeline_create(be, &op, 1, &pipeline)) {
		smol2d_tex_destroy(be, tex);
		return -1;
	}

	sprite.tex = tex;
	sprite.x = W - 4;
	sprite.y = H - 4;

	ret |= smol2d_tex_clear(be, backbuffer, csky);
	ret |= smol2d_pipeline_run(be, pipeline);
	ret |= smol2d_tex_renderto(be, backbuffer, &drawlist);
	ret |= smol2d_present(be);

	smol2d_pipeline_destroy(be, pipeline);
	smol2d_tex_destroy(be, tex);

	return ret;
}

static void handframe(uint8_t *frame, enum smol2d_colourspace cs)
{
	const struct smol2d_colour *csky = skyfor(cs);
	const struct smol2d_colour *cbar = barfor(cs);
	const struct smol2d_colour *cdot = cs == SMOL2D_CS_C8 ? &idot : &dot;
	unsigned int bpp = smol2d_cs_bpp(cs);
	uint8_t pixels[TEX * TEX * 4];

	maketex(pixels, bpp, smol2d_colour_pixel(cs, cdot));

	/*
	 * What an overlay's frame has to come out as: the clear left alpha 0
	 * everywhere, the bar is half there, the sprite is opaque. These are
	 * the values and not just the same calls twice.
	 */
	if (cs == SMOL2D_CS_ARGB4444) {
		check(smol2d_colour_pixel(cs, csky) == 0x0000);
		check(smol2d_colour_pixel(cs, cbar) == 0x8fc2);
		check(smol2d_colour_pixel(cs, cdot) == 0xffff);
	} else if (cs == SMOL2D_CS_ARGB1555) {
		check(smol2d_colour_pixel(cs, csky) == 0x0000);
		check(smol2d_colour_pixel(cs, cbar) == 0xfb04);
		check(smol2d_colour_pixel(cs, cdot) == 0xffff);
	}

	smol2d_px_fill(frame, W, H, W * bpp, bpp, 0, 0, W, H,
		       smol2d_colour_pixel(cs, csky));
	smol2d_px_fill(frame, W, H, W * bpp, bpp, 10, 5, 20, 12,
		       smol2d_colour_pixel(cs, cbar));
	smol2d_px_blit(frame, W, H, W * bpp, pixels, TEX, TEX, TEX * bpp, bpp,
		       W - 4, H - 4, 0);
}

/*
 * What the owner should see: the frame in the surface's format, turned if it
 * was to be, and the padding never touched.
 */
static void expectsurface(const struct owner *o, const uint8_t *frame,
			  enum smol2d_colourspace cs, unsigned int surfbpp,
			  int rot180, const uint16_t *lut, const uint32_t *lut32)
{
	uint8_t *want = calloc(o->stride, H);
	unsigned int y;

	if (cs == SMOL2D_CS_C8 && surfbpp == 2)
		smol2d_c8_copy_lut16(want, o->stride, frame, W, H, lut, rot180);
	else if (cs == SMOL2D_CS_C8 && surfbpp == 4)
		smol2d_c8_copy_lut32(want, o->stride, frame, W, H, lut32, rot180);
	else if (cs == SMOL2D_CS_RGB565 && surfbpp == 4)
		smol2d_rgb565_copy_argb32(want, o->stride,
					  (const uint16_t *) frame, W * 2, W, H,
					  rot180);
	else if (rot180)
		smol2d_px_copy_rot180(want, o->stride, frame, W * surfbpp, W, H,
				      surfbpp);
	else
		smol2d_px_copy(want, o->stride, frame, W * surfbpp, W, H, surfbpp);

	for (y = 0; y < H; y++) {
		const uint8_t *row = o->pixels + (size_t)y * o->stride;

		check(!memcmp(row, want + (size_t)y * o->stride, W * surfbpp));
		/* the padding was zero when the owner handed it over */
		check(!memcmp(row + W * surfbpp, want + (size_t)y * o->stride +
			      W * surfbpp, (size_t)PAD * surfbpp));
	}

	free(want);
}

struct testcase {
	const char *name;
	enum smol2d_colourspace cs;
	uint32_t fourcc;
	unsigned int surfbpp;
	int rot180;
	int viaenv;
};

static void runcase(const struct testcase *tc)
{
	struct smol2d_palette palette;
	uint16_t lut[256];
	uint32_t lut32[256];
	struct owner o;
	uint8_t *frame;
	void *be;
	unsigned int i;
	int ret;

	printf("-- %s\n", tc->name);

	if (owner_create(&o, tc->surfbpp)) {
		check(!"owner_create");
		return;
	}

	if (tc->viaenv) {
		char spec[64], fd[16];

		snprintf(fd, sizeof(fd), "%d", o.fd);
		snprintf(spec, sizeof(spec), "%ux%u:%c%c%c%c:%u", W, H,
			 (char)(tc->fourcc & 0xff), (char)((tc->fourcc >> 8) & 0xff),
			 (char)((tc->fourcc >> 16) & 0xff), (char)(tc->fourcc >> 24),
			 o.stride);
		setenv("SMOL2D_SURFACE_FD", fd, 1);
		setenv("SMOL2D_SURFACE", spec, 1);
		if (tc->rot180)
			setenv("SMOL2D_ROTATE", "180", 1);
		else
			unsetenv("SMOL2D_ROTATE");

		ret = smol2d_init(&be, tc->cs);

		unsetenv("SMOL2D_SURFACE_FD");
		unsetenv("SMOL2D_SURFACE");
		unsetenv("SMOL2D_ROTATE");
	} else {
		struct smol2d_surface surface = {
			.fd = o.fd,
			.width = W,
			.height = H,
			.stride = o.stride,
			.fourcc = tc->fourcc,
		};

		ret = smol2d_init_surfaces(&be, tc->cs, &surface, 1);
		if (!ret && tc->rot180)
			ret = smol2d_setrotation(be, 180);
	}

	if (ret) {
		check(!"init");
		owner_destroy(&o);
		return;
	}

	memset(&palette, 0, sizeof(palette));
	palette.colours[1] = sky.chunky;
	palette.colours[2] = bar.chunky;
	palette.colours[3] = dot.chunky;
	for (i = 0; i < 256; i++) {
		lut[i] = smol2d_rgb565(palette.colours[i].r, palette.colours[i].g,
				       palette.colours[i].b);
		lut32[i] = 0xff000000u | ((uint32_t) palette.colours[i].r << 16) |
			   ((uint32_t) palette.colours[i].g << 8) |
			   palette.colours[i].b;
	}
	check(!smol2d_setpalette(be, &palette));

	check(!drawframe(be, tc->cs));

	frame = calloc(W * smol2d_cs_bpp(tc->cs), H);
	handframe(frame, tc->cs);
	expectsurface(&o, frame, tc->cs, tc->surfbpp, tc->rot180, lut, lut32);
	free(frame);

	/* a second frame lands the same way; nothing is left from the first */
	check(!drawframe(be, tc->cs));

	smol2d_close(be);
	owner_destroy(&o);
}

/* A smaller backbuffer stretched to the surface, then the full size again */
static void scaled(void)
{
	struct smol2d_surface surface;
	struct smol2d_tex *bb;
	struct owner o;
	uint16_t want = (uint16_t)smol2d_colour_pixel(SMOL2D_CS_RGB565, &bar);
	uint8_t *frame;
	unsigned int x, y;
	void *be;

	printf("-- RGB565 into RG16, stretched and back\n");

	if (owner_create(&o, 2)) {
		check(!"owner_create");
		return;
	}

	surface.fd = o.fd;
	surface.width = W;
	surface.height = H;
	surface.stride = o.stride;
	surface.fourcc = DRM_FORMAT_RGB565;

	if (smol2d_init_surfaces(&be, SMOL2D_CS_RGB565, &surface, 1)) {
		check(!"init");
		owner_destroy(&o);
		return;
	}

	check(!smol2d_setsource(be, W / 2, H / 2));
	bb = smol2d_getbackbuffer(be);
	check(bb->w == W / 2 && bb->h == H / 2);
	check(!smol2d_tex_clear(be, bb, &bar));
	check(!smol2d_present(be));
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			check(((uint16_t *)(o.pixels + (size_t)y * o.stride))[x] == want);

	/* bigger than the display is refused and changes nothing */
	check(smol2d_setsource(be, W * 2, H));
	bb = smol2d_getbackbuffer(be);
	check(bb->w == W / 2 && bb->h == H / 2);

	check(!smol2d_setsource(be, W, H));
	check(!drawframe(be, SMOL2D_CS_RGB565));
	frame = calloc(W * 2, H);
	handframe(frame, SMOL2D_CS_RGB565);
	expectsurface(&o, frame, SMOL2D_CS_RGB565, 2, 0, NULL, NULL);
	free(frame);

	smol2d_close(be);
	owner_destroy(&o);
}

/* Stretched and turned: the top left corner of the frame lands bottom right */
static void scaled_turned(void)
{
	struct smol2d_surface surface;
	struct smol2d_tex *bb, *tex;
	struct owner o;
	struct smol2d_op op = { 0 };
	struct smol2d_pipeline *pipeline;
	uint16_t wbar = (uint16_t)smol2d_colour_pixel(SMOL2D_CS_RGB565, &bar);
	uint16_t wsky = (uint16_t)smol2d_colour_pixel(SMOL2D_CS_RGB565, &sky);
	unsigned int x, y;
	void *be;

	printf("-- RGB565 into RG16, stretched and turned\n");

	if (owner_create(&o, 2)) {
		check(!"owner_create");
		return;
	}

	surface.fd = o.fd;
	surface.width = W;
	surface.height = H;
	surface.stride = o.stride;
	surface.fourcc = DRM_FORMAT_RGB565;

	if (smol2d_init_surfaces(&be, SMOL2D_CS_RGB565, &surface, 1)) {
		check(!"init");
		owner_destroy(&o);
		return;
	}

	check(!smol2d_setrotation(be, 180));
	check(!smol2d_setsource(be, W / 2, H / 2));
	bb = smol2d_getbackbuffer(be);

	op.type = SMOL2D_OP_FILL;
	op.dst = bb;
	op.fill.rect.w = W / 4;
	op.fill.rect.h = H / 4;
	op.fill.colour = bar;
	check(!smol2d_pipeline_create(be, &op, 1, &pipeline));
	check(!smol2d_tex_clear(be, bb, &sky));
	check(!smol2d_pipeline_run(be, pipeline));
	check(!smol2d_present(be));
	smol2d_pipeline_destroy(be, pipeline);

	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			check(((uint16_t *)(o.pixels + (size_t)y * o.stride))[x] ==
			      (x >= W / 2 && y >= H / 2 ? wbar : wsky));

	/* and nothing past what a dumb buffer can be */
	check(smol2d_tex_create(be, &tex, 0x10000, 1));

	smol2d_close(be);
	owner_destroy(&o);
}

/* How many times this process has a memfd called name mapped */
static int mappings(const char *name)
{
	char line[512], want[64];
	FILE *f = fopen("/proc/self/maps", "r");
	int n = 0;

	snprintf(want, sizeof(want), "/memfd:%s ", name);
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f))
		n += strstr(line, want) != NULL;
	fclose(f);

	return n;
}

/*
 * A ring with no way to say which buffer is finished is cut down to its first
 * buffer, and the others are let go.
 */
static void ring_without_bus(void)
{
	struct smol2d_surface surfaces[2];
	struct owner o[2];
	void *be;
	unsigned int i;

	printf("-- a ring with nobody to flip it uses one buffer\n");

	for (i = 0; i < 2; i++) {
		if (owner_create(&o[i], 2)) {
			check(!"owner_create");
			return;
		}
		surfaces[i].fd = o[i].fd;
		surfaces[i].width = W;
		surfaces[i].height = H;
		surfaces[i].stride = o[i].stride;
		surfaces[i].fourcc = DRM_FORMAT_RGB565;
	}

	if (smol2d_init_surfaces(&be, SMOL2D_CS_RGB565, surfaces, 2)) {
		check(!"init");
	} else {
		/* the test's own two, and the one buffer the backend kept */
		check(mappings("smol2d-surface") == 3);
		check(!drawframe(be, SMOL2D_CS_RGB565));
		smol2d_close(be);
	}

	for (i = 0; i < 2; i++)
		owner_destroy(&o[i]);
}

static void refused(const char *name, enum smol2d_colourspace cs, uint32_t fourcc)
{
	struct owner o;
	struct smol2d_surface surface;
	void *be = NULL;

	printf("-- %s\n", name);

	if (owner_create(&o, 4)) {
		check(!"owner_create");
		return;
	}

	surface.fd = o.fd;
	surface.width = W;
	surface.height = H;
	surface.stride = o.stride;
	surface.fourcc = fourcc;

	check(smol2d_init_surfaces(&be, cs, &surface, 1));

	/* and the environment, one half at a time, is turned away too */
	setenv("SMOL2D_SURFACE", "64x48:RG16:160", 1);
	check(smol2d_init(&be, SMOL2D_CS_RGB565));
	unsetenv("SMOL2D_SURFACE");

	owner_destroy(&o);
}

int main(void)
{
	static const struct testcase cases[] = {
		{ "RGB565 into RG16", SMOL2D_CS_RGB565, DRM_FORMAT_RGB565, 2, 0, 0 },
		{ "RGB565 into RG16, turned", SMOL2D_CS_RGB565, DRM_FORMAT_RGB565, 2, 1, 0 },
		{ "RGB565 into RG16 from the environment, turned",
		  SMOL2D_CS_RGB565, DRM_FORMAT_RGB565, 2, 1, 1 },
		{ "ARGB8888 into AR24", SMOL2D_CS_ARGB8888, DRM_FORMAT_ARGB8888, 4, 0, 0 },
		{ "ARGB8888 into XR24, turned", SMOL2D_CS_ARGB8888, DRM_FORMAT_XRGB8888, 4, 1, 1 },
		{ "C8 into RG16 through the palette", SMOL2D_CS_C8, DRM_FORMAT_RGB565, 2, 0, 0 },
		{ "C8 into RG16 through the palette, turned", SMOL2D_CS_C8, DRM_FORMAT_RGB565, 2, 1, 1 },
		{ "C8 into C8", SMOL2D_CS_C8, DRM_FORMAT_C8, 1, 0, 0 },
		{ "C8 into C8, turned", SMOL2D_CS_C8, DRM_FORMAT_C8, 1, 1, 0 },
		{ "ARGB4444 into AR12", SMOL2D_CS_ARGB4444, DRM_FORMAT_ARGB4444, 2, 0, 0 },
		{ "ARGB4444 into AR12 from the environment, turned",
		  SMOL2D_CS_ARGB4444, DRM_FORMAT_ARGB4444, 2, 1, 1 },
		{ "ARGB1555 into AR15", SMOL2D_CS_ARGB1555, DRM_FORMAT_ARGB1555, 2, 0, 0 },
		{ "ARGB1555 into AR15 from the environment, turned",
		  SMOL2D_CS_ARGB1555, DRM_FORMAT_ARGB1555, 2, 1, 1 },
		{ "the colourspace's own format when none is given",
		  SMOL2D_CS_RGB565, 0, 2, 0, 0 },
		/*
		 * Into a layer with an alpha channel, which is what miyoodaemon
		 * hands out when something below it has to show through. Neither
		 * an indexed program nor one drawing 16 bit pixels is thereby
		 * stopped from using it: present() converts.
		 */
		{ "C8 into AR24", SMOL2D_CS_C8, DRM_FORMAT_ARGB8888, 4, 0, 0 },
		{ "C8 into AR24, turned", SMOL2D_CS_C8, DRM_FORMAT_ARGB8888, 4, 1, 0 },
		{ "RGB565 into AR24", SMOL2D_CS_RGB565, DRM_FORMAT_ARGB8888, 4, 0, 0 },
		{ "RGB565 into AR24, turned",
		  SMOL2D_CS_RGB565, DRM_FORMAT_ARGB8888, 4, 1, 0 },
	};
	unsigned int i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++)
		runcase(&cases[i]);

	scaled();
	scaled_turned();
	ring_without_bus();

	refused("ARGB8888 into RG16 is refused", SMOL2D_CS_ARGB8888, DRM_FORMAT_RGB565);
	refused("ARGB4444 into AR15 is refused", SMOL2D_CS_ARGB4444, DRM_FORMAT_ARGB1555);
	refused("ARGB1555 into RG16 is refused", SMOL2D_CS_ARGB1555, DRM_FORMAT_RGB565);
	refused("RGB565 into AR12 is refused", SMOL2D_CS_RGB565, DRM_FORMAT_ARGB4444);

	if (failures) {
		printf("%u checks failed\n", failures);
		return 1;
	}

	printf("ok\n");
	return 0;
}
