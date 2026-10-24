/*
 * True colour through every door at once: a backbuffer cleared to a colour,
 * a bar swept across it by a pipeline of fills, a scatter of small fills, and
 * a shower of colour keyed sprites bouncing over the lot. On a device with
 * the GE the big fills, the sprites and the present go through the engine and
 * the small fills stay on the CPU, so a frame exercises both paths and the
 * order between them.
 *
 * In a colourspace with alpha it is an overlay instead: the backbuffer is
 * cleared to nothing, so whatever the display composes it over shows through,
 * the bar is half there, and the balls are solid. On a plane of its own above
 * a game that is a menu fading in; on a plane with nothing under it the clear
 * is black.
 *
 *	rgb565sprites [argb8888|argb4444|argb1555]
 */
#ifndef NOLIBC
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#endif

#include <smol2d.h>

#define BALL		32
#define NBALLS		24
#define BARW		48
#define NDOTS		16
#define DOT		6
#define FRAMERATE	60

struct ball {
	int x, y, dx, dy;
};

/*
 * A ball with a highlight on a key coloured ground. The key is pixel 0, which
 * is black in RGB565 and transparent black in ARGB8888 - the ball itself never
 * uses it, so there is nothing to confuse it with.
 */
static void makeball(enum smol2d_colourspace cs, uint8_t *pixels, uint8_t r,
		     uint8_t g, uint8_t b)
{
	const int c = BALL / 2;
	unsigned int bpp = smol2d_cs_bpp(cs);
	int x, y;

	for (y = 0; y < BALL; y++) {
		for (x = 0; x < BALL; x++) {
			int dx = x - c, dy = y - c;
			int d2 = dx * dx + dy * dy;
			struct smol2d_colour colour = {
				.chunky = { .r = r, .g = g, .b = b },
			};
			uint32_t pixel = 0;

			if (d2 < (c - 1) * (c - 1)) {
				/* lit from the top left */
				int hx = x - c / 2, hy = y - c / 2;

				if (hx * hx + hy * hy < (c / 3) * (c / 3)) {
					colour.chunky.r = (uint8_t)(r | 0x80);
					colour.chunky.g = (uint8_t)(g | 0x80);
					colour.chunky.b = (uint8_t)(b | 0x80);
				}

				pixel = smol2d_colour_pixel(cs, &colour);
				/* never the key, whatever the colour */
				if (!pixel)
					pixel = 1;
			}

			smol2d_px_put(pixels + ((size_t)y * BALL + x) * bpp, bpp, pixel);
		}
	}
}

static unsigned int rnd(unsigned int *seed, unsigned int n)
{
	*seed = *seed * 1103515245u + 12345u;
	return (*seed >> 16) % n;
}

int main(int argc, char **argv)
{
	struct smol2d_colour sky = { .chunky = { .r = 0x10, .g = 0x20, .b = 0x50 } };
	struct smol2d_colour bar = { .chunky = { .r = 0xf0, .g = 0xc0, .b = 0x20 } };
	enum smol2d_colourspace cs = SMOL2D_CS_RGB565;
	struct smol2d_pipeline *pipeline;
	struct smol2d_tex *backbuffer, *tex[3];
	struct smol2d_sprite sprites[NBALLS] = { 0 }, *list[NBALLS];
	struct smol2d_drawlist drawlist = { .sprites = list, .nsprites = NBALLS };
	struct smol2d_op ops[1 + NDOTS];
	struct ball balls[NBALLS];
	uint8_t *pixels;
	void *backend_cntx;
	unsigned int width, height, i, seed = 1, barx = 0;

	if (argc > 1 && !strcmp(argv[1], "argb8888"))
		cs = SMOL2D_CS_ARGB8888;
	else if (argc > 1 && !strcmp(argv[1], "argb4444"))
		cs = SMOL2D_CS_ARGB4444;
	else if (argc > 1 && !strcmp(argv[1], "argb1555"))
		cs = SMOL2D_CS_ARGB1555;

	/* an overlay: see-through where nothing is drawn, a backdrop half there */
	if (smol2d_cs_hasalpha(cs)) {
		sky.transparency = SMOL2D_TRANSPARENT;
		bar.transparency = 0x80;
	}

	if (smol2d_init(&backend_cntx, cs)) {
		fprintf(stderr, "could not open a display\n");
		return 1;
	}

	backbuffer = smol2d_getbackbuffer(backend_cntx);
	if (!backbuffer) {
		fprintf(stderr, "no backbuffer\n");
		smol2d_close(backend_cntx);
		return 1;
	}
	width = backbuffer->w;
	height = backbuffer->h;
	printf("%ux%u, %u bytes a pixel\n", width, height, smol2d_cs_bpp(cs));

	pixels = malloc((size_t)BALL * BALL * smol2d_cs_bpp(cs));
	if (!pixels) {
		smol2d_close(backend_cntx);
		return 1;
	}

	for (i = 0; i < 3; i++) {
		static const uint8_t colours[3][3] = {
			{ 0xe8, 0x2a, 0x60 }, { 0x7d, 0xf9, 0x40 }, { 0x40, 0x90, 0xff },
		};

		if (smol2d_tex_create(backend_cntx, &tex[i], BALL, BALL)) {
			fprintf(stderr, "no texture\n");
			smol2d_close(backend_cntx);
			return 1;
		}

		makeball(cs, pixels, colours[i][0], colours[i][1], colours[i][2]);
		if (smol2d_tex_load(backend_cntx, tex[i], pixels) ||
		    smol2d_tex_setkey(backend_cntx, tex[i], 0)) {
			fprintf(stderr, "could not load the texture\n");
			smol2d_close(backend_cntx);
			return 1;
		}
	}
	free(pixels);

	for (i = 0; i < NBALLS; i++) {
		balls[i].x = (int)rnd(&seed, width - BALL);
		balls[i].y = (int)rnd(&seed, height - BALL);
		balls[i].dx = (int)rnd(&seed, 5) - 2;
		balls[i].dy = (int)rnd(&seed, 5) - 2;
		if (!balls[i].dx && !balls[i].dy)
			balls[i].dx = 1;

		sprites[i].tex = tex[i % 3];
		list[i] = &sprites[i];
	}

	/* the bar is big enough for the engine; the dots are not, by design */
	memset(ops, 0, sizeof(ops));
	ops[0].type = SMOL2D_OP_FILL;
	ops[0].dst = backbuffer;
	ops[0].fill.rect.w = BARW;
	ops[0].fill.rect.h = height;
	ops[0].fill.colour = bar;
	for (i = 1; i <= NDOTS; i++) {
		ops[i].type = SMOL2D_OP_FILL;
		ops[i].dst = backbuffer;
		ops[i].fill.rect.w = DOT;
		ops[i].fill.rect.h = DOT;
	}

	if (smol2d_pipeline_create(backend_cntx, ops, 1 + NDOTS, &pipeline)) {
		fprintf(stderr, "no pipeline\n");
		smol2d_close(backend_cntx);
		return 1;
	}

	smol2d_setframerate(backend_cntx, FRAMERATE);

	while (!smol2d_waitkey(backend_cntx, 0)) {
		struct smol2d_op *op;

		if (smol2d_tex_clear(backend_cntx, backbuffer, &sky))
			break;

		op = smol2d_pipeline_params(pipeline, 0);
		op->fill.rect.x = (int)barx;
		barx = (barx + 2) % width;

		for (i = 1; i <= NDOTS; i++) {
			op = smol2d_pipeline_params(pipeline, i);
			op->fill.rect.x = (int)rnd(&seed, width + DOT) - DOT;
			op->fill.rect.y = (int)rnd(&seed, height + DOT) - DOT;
			op->fill.colour.chunky.r = (uint8_t)rnd(&seed, 256);
			op->fill.colour.chunky.g = (uint8_t)rnd(&seed, 256);
			op->fill.colour.chunky.b = (uint8_t)rnd(&seed, 256);
		}

		if (smol2d_pipeline_run(backend_cntx, pipeline))
			break;

		for (i = 0; i < NBALLS; i++) {
			struct ball *b = &balls[i];

			b->x += b->dx;
			b->y += b->dy;
			if (b->x < 0 || b->x + BALL > (int)width)
				b->dx = -b->dx;
			if (b->y < 0 || b->y + BALL > (int)height)
				b->dy = -b->dy;

			sprites[i].x = (unsigned int)(b->x < 0 ? 0 : b->x);
			sprites[i].y = (unsigned int)(b->y < 0 ? 0 : b->y);
		}

		if (smol2d_tex_renderto(backend_cntx, backbuffer, &drawlist))
			break;

		if (smol2d_present(backend_cntx))
			break;
	}

	smol2d_pipeline_destroy(backend_cntx, pipeline);
	for (i = 0; i < 3; i++)
		smol2d_tex_destroy(backend_cntx, tex[i]);
	smol2d_close(backend_cntx);
	return 0;
}
