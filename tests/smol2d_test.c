/*
 * Self-test for the software helpers in smol2d.h: the fills, blits and copies
 * for every depth against the C8 versions and against what they should do by
 * hand. No display needed. Exits 0 when everything is as it should be.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* small, so the row buffer in rgb565_copy_argb32 fills several times a row */
#define SMOL2D_ROW_MAX	8

#include <smol2d.h>
#include <smol2d_keys.h>

static unsigned int failures;

#define check(cond) do {							\
	if (!(cond)) {								\
		printf("%s:%d: %s\n", __FILE__, __LINE__, #cond);		\
		failures++;							\
	}									\
} while (0)

#define W	13
#define H	7

/*
 * A surface of w x h pixels at bpp with a stride padded past the width by pad
 * pixels, since a stride is a whole number of pixels.
 */
struct surface {
	unsigned int w, h, bpp, stride;
	uint8_t *pixels;
};

static void surface_init(struct surface *s, unsigned int w, unsigned int h,
			 unsigned int bpp, unsigned int pad)
{
	s->w = w;
	s->h = h;
	s->bpp = bpp;
	s->stride = (w + pad) * bpp;
	s->pixels = calloc(s->stride, h);
}

static uint32_t at(const struct surface *s, unsigned int x, unsigned int y)
{
	return smol2d_px_get(s->pixels + (size_t)y * s->stride + (size_t)x * s->bpp,
			     s->bpp);
}

static void set(struct surface *s, unsigned int x, unsigned int y, uint32_t p)
{
	smol2d_px_put(s->pixels + (size_t)y * s->stride + (size_t)x * s->bpp,
		      s->bpp, p);
}

/* A pixel value that fits the depth and is not 0 or the key for any x, y */
static uint32_t pattern(unsigned int bpp, unsigned int x, unsigned int y)
{
	uint32_t p = 0x01010101u * (uint32_t)(1 + x + y * 16);

	switch (bpp) {
	case 1:
		return p & 0xff;
	case 2:
		return p & 0xffff;
	default:
		return p;
	}
}

/*
 * The true colour stretch: a frame smaller than the display blown up to fill
 * it, nearest neighbour.  Checked at an exact doubling, which has its own
 * path that writes pixel pairs, at 1:1, which is a straight copy, and at a
 * ratio that is neither, which steps a 16.16 accumulator.  A source pitch
 * wider than the source is used throughout so a stretch that walks rows by
 * width rather than by pitch is caught.
 */
static void test_px_scale16(void)
{
	enum { SW = 4, SH = 3, PAD = 2 };
	uint16_t src[(SW + PAD) * SH];
	uint16_t dst[16 * 9];
	unsigned int x, y;

	for (y = 0; y < SH; y++)
		for (x = 0; x < SW + PAD; x++)
			src[y * (SW + PAD) + x] = (uint16_t)(1 + y * 16 + x);

	/* exact doubling */
	memset(dst, 0, sizeof(dst));
	smol2d_px_scale16(dst, SW * 2 * 2, SW * 2, SH * 2,
			  src, (SW + PAD) * 2, SW, SH);
	for (y = 0; y < SH * 2; y++)
		for (x = 0; x < SW * 2; x++)
			check(dst[y * SW * 2 + x] ==
			      src[(y / 2) * (SW + PAD) + (x / 2)]);

	/* 1:1 */
	memset(dst, 0, sizeof(dst));
	smol2d_px_scale16(dst, SW * 2, SW, SH, src, (SW + PAD) * 2, SW, SH);
	for (y = 0; y < SH; y++)
		for (x = 0; x < SW; x++)
			check(dst[y * SW + x] == src[y * (SW + PAD) + x]);

	/* 4x3 -> 16x9, neither doubling nor 1:1 */
	memset(dst, 0, sizeof(dst));
	smol2d_px_scale16(dst, 16 * 2, 16, 9, src, (SW + PAD) * 2, SW, SH);
	for (y = 0; y < 9; y++)
		for (x = 0; x < 16; x++)
			check(dst[y * 16 + x] ==
			      src[(y * SH / 9) * (SW + PAD) + (x * SW / 16)]);

	/* the corners land where they should */
	check(dst[0] == src[0]);
	check(dst[8 * 16 + 15] == src[2 * (SW + PAD) + 3]);
}

static void test_rect_clip(void)
{
	int x, y;
	unsigned int w, h;

	x = -2; y = -3; w = 5; h = 6;
	check(smol2d_rect_clip(&x, &y, &w, &h, 10, 10));
	check(x == 0 && y == 0 && w == 3 && h == 3);

	x = 8; y = 8; w = 5; h = 5;
	check(smol2d_rect_clip(&x, &y, &w, &h, 10, 10));
	check(x == 8 && y == 8 && w == 2 && h == 2);

	x = 10; y = 0; w = 1; h = 1;
	check(!smol2d_rect_clip(&x, &y, &w, &h, 10, 10));

	x = -5; y = 0; w = 5; h = 1;
	check(!smol2d_rect_clip(&x, &y, &w, &h, 10, 10));

	x = 0; y = 0; w = 0; h = 1;
	check(!smol2d_rect_clip(&x, &y, &w, &h, 10, 10));

	x = 2; y = 2; w = 3; h = 3;
	check(smol2d_rect_clip(&x, &y, &w, &h, 10, 10));
	check(x == 2 && y == 2 && w == 3 && h == 3);
}

static void test_fill(unsigned int bpp)
{
	struct surface s;
	unsigned int x, y;
	uint32_t p = pattern(bpp, 3, 3);

	surface_init(&s, W, H, bpp, 3);

	/* straddling two edges: only the part on the surface */
	smol2d_px_fill(s.pixels, W, H, s.stride, bpp, -2, 4, 5, 10, p);
	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			if (x < 3 && y >= 4)
				check(at(&s, x, y) == p);
			else
				check(at(&s, x, y) == 0);
		}
	}

	/* nothing past the width is touched */
	for (y = 0; y < H; y++)
		check(at(&s, W, y) == 0 && at(&s, W + 2, y) == 0);

	free(s.pixels);
}

static void test_fill_masked(unsigned int bpp)
{
	struct surface s;
	struct smol2d_mask mask;
	unsigned int x, y;
	uint32_t p = pattern(bpp, 1, 2);

	surface_init(&s, W, H, bpp, 1);

	mask.w = W;
	mask.h = H;
	mask.stride = (W + 7) / 8;
	mask.bits = calloc(mask.stride, H);

	/* every other pixel, on a diagonal */
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			if ((x + y) & 1)
				mask.bits[y * mask.stride + x / 8] |= 0x80u >> (x % 8);

	smol2d_px_fill_masked(s.pixels, W, H, s.stride, bpp, 0, 0, W, H, p, &mask);

	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			check(at(&s, x, y) == (((x + y) & 1) ? p : 0));

	free(mask.bits);
	free(s.pixels);
}

static void test_blit(unsigned int bpp)
{
	struct surface src, dst;
	unsigned int x, y;
	const unsigned int sw = 4, sh = 3;
	uint32_t key = pattern(bpp, 0, 0);

	surface_init(&src, sw, sh, bpp, 2);
	surface_init(&dst, W, H, bpp, 5);

	for (y = 0; y < sh; y++)
		for (x = 0; x < sw; x++)
			set(&src, x, y, pattern(bpp, x, y));

	/* the key is the top left pixel of the source and nothing else */
	for (y = 0; y < sh; y++)
		for (x = 0; x < sw; x++)
			check((at(&src, x, y) == key) == (x == 0 && y == 0));

	/* opaque, hanging off the bottom right */
	smol2d_px_blit(dst.pixels, W, H, dst.stride, src.pixels, sw, sh, src.stride,
		       bpp, W - 2, H - 2, -1);
	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			if (x >= W - 2 && y >= H - 2)
				check(at(&dst, x, y) ==
				      pattern(bpp, x - (W - 2), y - (H - 2)));
			else
				check(at(&dst, x, y) == 0);
		}
	}

	/* keyed, in the middle: the keyed pixel leaves what was there */
	memset(dst.pixels, 0, (size_t)dst.stride * H);
	set(&dst, 2, 2, 0x5a);
	smol2d_px_blit(dst.pixels, W, H, dst.stride, src.pixels, sw, sh, src.stride,
		       bpp, 2, 2, (int)key);
	check(at(&dst, 2, 2) == 0x5a);
	for (y = 0; y < sh; y++)
		for (x = 0; x < sw; x++)
			if (x || y)
				check(at(&dst, 2 + x, 2 + y) == pattern(bpp, x, y));

	/* entirely off the surface: nothing happens */
	smol2d_px_blit(dst.pixels, W, H, dst.stride, src.pixels, sw, sh, src.stride,
		       bpp, W, 0, -1);
	smol2d_px_blit(dst.pixels, W, H, dst.stride, src.pixels, sw, sh, src.stride,
		       bpp, 0, H, -1);
	check(at(&dst, W - 1, 0) == 0 && at(&dst, 0, H - 1) == 0);

	free(src.pixels);
	free(dst.pixels);
}

static void test_copy(unsigned int bpp)
{
	struct surface src, dst, rot;
	unsigned int x, y;

	surface_init(&src, W, H, bpp, 3);
	surface_init(&dst, W, H, bpp, 7);
	surface_init(&rot, W, H, bpp, 1);

	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			set(&src, x, y, pattern(bpp, x, y));

	smol2d_px_copy(dst.pixels, dst.stride, src.pixels, src.stride, W, H, bpp);
	smol2d_px_copy_rot180(rot.pixels, rot.stride, src.pixels, src.stride, W, H, bpp);

	for (y = 0; y < H; y++) {
		for (x = 0; x < W; x++) {
			check(at(&dst, x, y) == pattern(bpp, x, y));
			check(at(&rot, x, y) == pattern(bpp, W - 1 - x, H - 1 - y));
		}
	}

	/* turning it twice is the straight copy */
	smol2d_px_copy_rot180(dst.pixels, dst.stride, rot.pixels, rot.stride, W, H, bpp);
	for (y = 0; y < H; y++)
		for (x = 0; x < W; x++)
			check(at(&dst, x, y) == pattern(bpp, x, y));

	free(src.pixels);
	free(dst.pixels);
	free(rot.pixels);
}

/*
 * A blit carries alpha across rather than blending: a transparent source
 * pixel lands as a transparent pixel over whatever was there, and only the
 * key leaves anything out.
 */
static void test_alpha_carried(void)
{
	uint16_t dst[4] = { 0xffff, 0xffff, 0xffff, 0xffff };
	const uint16_t src[4] = { 0x0000, 0x8f00, 0x00f0, 0xf00f };

	smol2d_px_blit((uint8_t *)dst, 4, 1, 8, (const uint8_t *)src, 4, 1, 8, 2,
		       0, 0, -1);
	check(dst[0] == 0x0000 && dst[1] == 0x8f00 && dst[2] == 0x00f0 &&
	      dst[3] == 0xf00f);

	dst[0] = dst[1] = dst[2] = dst[3] = 0xffff;
	smol2d_px_blit((uint8_t *)dst, 4, 1, 8, (const uint8_t *)src, 4, 1, 8, 2,
		       0, 0, 0);
	check(dst[0] == 0xffff && dst[1] == 0x8f00 && dst[2] == 0x00f0 &&
	      dst[3] == 0xf00f);
}

/* The one byte helpers and the any depth ones at one byte are the same thing */
static void test_c8_agrees(void)
{
	uint8_t a[W * H], b[W * H], src[4 * 3], out_a[W * H], out_b[W * H];
	unsigned int i;

	for (i = 0; i < sizeof(src); i++)
		src[i] = (uint8_t)(i % 3 ? i : 7);

	memset(a, 1, sizeof(a));
	memset(b, 1, sizeof(b));
	smol2d_c8_fill(a, W, H, -1, 2, 4, 20, 9);
	smol2d_px_fill(b, W, H, W, 1, -1, 2, 4, 20, 9);
	check(!memcmp(a, b, sizeof(a)));

	smol2d_c8_blit(a, W, H, src, 4, 3, 11, 5, 7);
	smol2d_px_blit(b, W, H, W, src, 4, 3, 4, 1, 11, 5, 7);
	check(!memcmp(a, b, sizeof(a)));

	smol2d_c8_copy_rot180(out_a, W, a, W, H);
	smol2d_px_copy_rot180(out_b, W, b, W, W, H, 1);
	check(!memcmp(out_a, out_b, sizeof(out_a)));
}

static void test_colours(void)
{
	const struct smol2d_colour c = { .chunky = { .r = 0xff, .g = 0x80, .b = 0x08 } };
	const struct smol2d_colour i = { .indexed = { .index = 200 } };
	const struct smol2d_colour none = SMOL2D_COLOUR_NONE;
	const struct smol2d_colour half = smol2d_colour_argb(0x80, 0xff, 0x80, 0x08);
	const struct smol2d_colour faint = smol2d_colour_argb(0x7f, 0xff, 0x80, 0x08);

	check(smol2d_cs_bpp(SMOL2D_CS_C8) == 1);
	check(smol2d_cs_bpp(SMOL2D_CS_RGB565) == 2);
	check(smol2d_cs_bpp(SMOL2D_CS_ARGB8888) == 4);
	check(smol2d_cs_bpp(SMOL2D_CS_ARGB4444) == 2);
	check(smol2d_cs_bpp(SMOL2D_CS_ARGB1555) == 2);

	check(!smol2d_cs_hasalpha(SMOL2D_CS_C8));
	check(!smol2d_cs_hasalpha(SMOL2D_CS_RGB565));
	check(smol2d_cs_hasalpha(SMOL2D_CS_ARGB8888));
	check(smol2d_cs_hasalpha(SMOL2D_CS_ARGB4444));
	check(smol2d_cs_hasalpha(SMOL2D_CS_ARGB1555));

	check(smol2d_rgb565(0xff, 0xff, 0xff) == 0xffff);
	check(smol2d_rgb565(0xff, 0, 0) == 0xf800);
	check(smol2d_rgb565(0, 0xff, 0) == 0x07e0);
	check(smol2d_rgb565(0, 0, 0xff) == 0x001f);

	check(smol2d_argb4444(0xff, 0xff, 0xff, 0xff) == 0xffff);
	check(smol2d_argb4444(0xff, 0, 0, 0) == 0xf000);
	check(smol2d_argb4444(0, 0xff, 0, 0) == 0x0f00);
	check(smol2d_argb4444(0, 0, 0xff, 0) == 0x00f0);
	check(smol2d_argb4444(0, 0, 0, 0xff) == 0x000f);
	check(smol2d_argb4444(0x12, 0x34, 0x56, 0x78) == 0x1357);

	check(smol2d_argb1555(0xff, 0xff, 0xff, 0xff) == 0xffff);
	check(smol2d_argb1555(0xff, 0, 0, 0) == 0x8000);
	check(smol2d_argb1555(0x7f, 0, 0, 0) == 0x0000);
	check(smol2d_argb1555(0, 0xff, 0, 0) == 0x7c00);
	check(smol2d_argb1555(0, 0, 0xff, 0) == 0x03e0);
	check(smol2d_argb1555(0, 0, 0, 0xff) == 0x001f);

	/* a colour left as it was is opaque everywhere */
	check(c.transparency == 0);
	check(smol2d_colour_pixel(SMOL2D_CS_C8, &i) == 200);
	check(smol2d_colour_pixel(SMOL2D_CS_RGB565, &c) == 0xfc01);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB8888, &c) == 0xffff8008);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB4444, &c) == 0xff80);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB1555, &c) == 0xfe01);

	/* nothing at all is alpha 0 with alpha, and still a colour without */
	check(none.transparency == SMOL2D_TRANSPARENT);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB8888, &none) == 0);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB4444, &none) == 0);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB1555, &none) == 0);
	check(smol2d_colour_pixel(SMOL2D_CS_RGB565, &none) == 0);
	check(smol2d_colour_pixel(SMOL2D_CS_C8, &none) == 0);

	/* half way: the top bits of the alpha, where there is room for them */
	check(half.transparency == 0x7f);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB8888, &half) == 0x80ff8008);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB4444, &half) == 0x8f80);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB1555, &half) == 0xfe01);
	check(smol2d_colour_pixel(SMOL2D_CS_ARGB1555, &faint) == 0x7e01);
	check(smol2d_colour_pixel(SMOL2D_CS_RGB565, &half) == 0xfc01);
}

/*
 * The software display's composing: over an opaque frame, over another
 * layer, a fill and a coverage mask, and the clipping on all four sides.
 */
static void test_over(void)
{
	uint32_t frame[4 * 3], layer[3 * 2];
	uint8_t cov[3 * 2] = { 0, 128, 255, 255, 128, 0 };
	unsigned int i;

	/* the ends: nothing over, all over */
	check(smol2d_argb_over_opaque(0x123456, 0x00ffffff) == 0x123456);
	check(smol2d_argb_over_opaque(0x123456, 0xffabcdef) == 0xabcdef);
	/* half of white over black is mid grey, and opaque */
	check(smol2d_argb_over_opaque(0x000000, 0x80ffffff) == 0x808080);
	/* over a layer: half over nothing keeps its colour and its alpha */
	check(smol2d_argb_over(0x00000000, 0x80ff0000) == 0x80ff0000);
	/* half over half is three quarters */
	check((smol2d_argb_over(0x800000ff, 0x80ff0000) >> 24) == 0xbf);

	for (i = 0; i < 12; i++)
		frame[i] = 0x000000;
	for (i = 0; i < 6; i++)
		layer[i] = i & 1 ? 0xffffffff : 0x00ffffff;
	/* at (2, 2): one column and one row of it land */
	smol2d_px_over((uint8_t *)frame, 4, 3, 16, (const uint8_t *)layer, 3, 2, 12, 2, 2, 1);
	check(frame[2 * 4 + 2] == 0x000000 && frame[2 * 4 + 3] == 0xffffff);
	check(frame[1 * 4 + 3] == 0x000000);
	/* at (-1, -1): the layer's bottom right corner lands at (0, 0) */
	smol2d_px_over((uint8_t *)frame, 4, 3, 16, (const uint8_t *)layer, 3, 2, 12, -1, -1, 1);
	check(frame[0] == 0x000000 && frame[1] == 0xffffff && frame[4] == 0x000000);

	for (i = 0; i < 12; i++)
		frame[i] = 0x000000;
	smol2d_px_fill_over((uint8_t *)frame, 4, 3, 16, 1, 1, 9, 9, 0x80ffffff, 1);
	check(frame[0] == 0x000000 && frame[5] == 0x808080 && frame[11] == 0x808080);

	for (i = 0; i < 12; i++)
		frame[i] = 0x000000;
	smol2d_a8_over((uint8_t *)frame, 4, 3, 16, cov, 3, 2, 3, 0, 0, 0xff00ff00, 1);
	check(frame[0] == 0x000000 && frame[1] == 0x008000 && frame[2] == 0x00ff00);
	check(frame[4] == 0x00ff00 && frame[6] == 0x000000 && frame[3] == 0x000000);
}

/* Every named key, from its Linux code and from its keysym, as a viewer sends it */
static void test_keys(void)
{
	static const struct {
		uint32_t keysym;
		enum smol2d_key key;
	} keys[] = {
		{ ' ', SMOL2D_KEY_SPACE }, { 0xff52, SMOL2D_KEY_UP },
		{ 0xff54, SMOL2D_KEY_DOWN }, { 0xff51, SMOL2D_KEY_LEFT },
		{ 0xff53, SMOL2D_KEY_RIGHT }, { 0xff0d, SMOL2D_KEY_ENTER },
		{ 0xff8d, SMOL2D_KEY_ENTER }, { 0xff1b, SMOL2D_KEY_ESC },
		{ 0xffe3, SMOL2D_KEY_CTRL }, { 0xffe4, SMOL2D_KEY_CTRL },
		{ 0xffe1, SMOL2D_KEY_SHIFT }, { 0xffe2, SMOL2D_KEY_SHIFT },
		{ 0xffe9, SMOL2D_KEY_ALT }, { 0xffea, SMOL2D_KEY_ALT },
		{ 0xff09, SMOL2D_KEY_TAB }, { 'y', SMOL2D_KEY_Y }, { 'Y', SMOL2D_KEY_Y },
		{ 'n', SMOL2D_KEY_N }, { '0', SMOL2D_KEY_0 }, { '1', SMOL2D_KEY_1 },
		{ '5', SMOL2D_KEY_5 }, { '9', SMOL2D_KEY_9 }, { ',', SMOL2D_KEY_COMMA },
		{ '.', SMOL2D_KEY_PERIOD }, { '-', SMOL2D_KEY_MINUS },
		{ 0xffad, SMOL2D_KEY_MINUS }, { '=', SMOL2D_KEY_EQUALS },
		{ '+', SMOL2D_KEY_EQUALS }, { 0xffab, SMOL2D_KEY_EQUALS },
		{ 'a', SMOL2D_KEY_OTHER }, { 0xffbe, SMOL2D_KEY_OTHER },
	};
	unsigned int i;

	for (i = 0; i < sizeof(keys) / sizeof(keys[0]); i++)
		check(smol2d_code_key(smol2d_keysym_code(keys[i].keysym)) == keys[i].key);

	check(smol2d_code_key(0) == SMOL2D_KEY_OTHER);
}

/* RGB565 to ARGB8888, rows longer than the row buffer, both ways round */
static void test_rgb565_argb32(void)
{
	enum { CW = 21, CH = 3 };
	uint16_t src[CH][CW + 2];
	uint32_t dst[CH][CW];
	unsigned int x, y;
	int rot;

	for (y = 0; y < CH; y++)
		for (x = 0; x < CW + 2; x++)
			src[y][x] = (uint16_t)(y * 0x1111 + x * 0x0841);

	for (rot = 0; rot < 2; rot++) {
		memset(dst, 0, sizeof(dst));
		smol2d_rgb565_copy_argb32(dst, sizeof(dst[0]), &src[0][0],
					  sizeof(src[0]), CW, CH, rot);
		for (y = 0; y < CH; y++)
			for (x = 0; x < CW; x++) {
				uint16_t p = rot ? src[CH - 1 - y][CW - 1 - x] : src[y][x];
				uint32_t r = (p >> 11) & 0x1f, g = (p >> 5) & 0x3f, b = p & 0x1f;

				check(dst[y][x] == (0xff000000u |
						    (((r << 3) | (r >> 2)) << 16) |
						    (((g << 2) | (g >> 4)) << 8) |
						    ((b << 3) | (b >> 2))));
			}
	}
}

int main(void)
{
	static const unsigned int depths[] = { 1, 2, 4 };
	unsigned int i;

	test_rect_clip();
	test_px_scale16();
	test_colours();
	test_c8_agrees();

	for (i = 0; i < sizeof(depths) / sizeof(depths[0]); i++) {
		test_fill(depths[i]);
		test_fill_masked(depths[i]);
		test_blit(depths[i]);
		test_copy(depths[i]);
	}

	test_alpha_carried();
	test_keys();
	test_rgb565_argb32();
	test_over();

	if (failures) {
		printf("%u checks failed\n", failures);
		return 1;
	}

	printf("ok\n");
	return 0;
}
