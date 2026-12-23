/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * smolov_rfb.h - an overlay's composed frame on a smolrfb server, and the
 * viewers' keys and pointer into the overlay. Header only; include it after
 * smolrfb.h (which, under glibc, fpgaslop's slop_smolrfb.h brings in).
 *
 *	static struct smolov_rfb g;
 *	struct smolrfb_input in;
 *
 *	g.ov = smolov_new("A3000", &ops);
 *	smolov_rfb_input(&g, &in);
 *	smolrfb_open(&rfb, bind, port, w, h, "A3000", &in);
 *	smolov_rfb_attach(&g, &rfb, w, h);
 *	for (;;) {
 *		smolov_compose(g.ov, pic, pw, ph, pw);
 *		smolov_rfb_present(&g);
 *		smolrfb_poll(&rfb, 5);
 *	}
 *
 * The frame changes size with the picture and the bar. Every viewer that
 * listed DesktopSize follows it; while one that did not is connected, the
 * frame stays the size that viewer has and the picture is centred in it.
 */
#ifndef SMOLOV_RFB_H
#define SMOLOV_RFB_H

#include "smolov.h"

struct smolov_rfb {
	struct smolov *ov;
	struct smolrfb *rfb;
	int fw, fh;		/* what the viewers have */
	uint32_t *prev;		/* what they were sent, for the damage */
	size_t pcap;
	int have_prev;
	uint64_t fixed_ns;	/* when the frame was last held at fw x fh */
};

static inline void smolov_rfb_key(void *u, uint32_t keysym, int down)
{
	struct smolov_rfb *g = (struct smolov_rfb *)u;

	smolov_key(g->ov, keysym, down);
}

static inline void smolov_rfb_pointer_c(void *u, int client, int x, int y,
					unsigned int buttons)
{
	struct smolov_rfb *g = (struct smolov_rfb *)u;

	smolov_pointer(g->ov, client, x, y, buttons,
		       g->rfb && smolrfb_client_relative(g->rfb, client));
}

static inline void smolov_rfb_input(struct smolov_rfb *g, struct smolrfb_input *in)
{
	memset(in, 0, sizeof(*in));
	in->key = smolov_rfb_key;
	in->pointer_c = smolov_rfb_pointer_c;
	in->user = g;
}

/* After smolrfb_open: the server, and the size it was opened at */
static inline void smolov_rfb_attach(struct smolov_rfb *g, struct smolrfb *rfb,
				     int w, int h)
{
	g->rfb = rfb;
	g->fw = w;
	g->fh = h;
	g->have_prev = 0;
}

static inline uint64_t smolov_rfb_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/*
 * The frame smolov_compose() just made, to the viewers: the size first if it
 * changed, then the rows that differ from what they were sent. 1 if the
 * viewers could not follow a new size - the frame is held at theirs now, so
 * compose again before presenting.
 */
static inline int smolov_rfb_present(struct smolov_rfb *g)
{
	int w, h, y, y0 = -1;
	const uint32_t *o = smolov_output(g->ov, &w, &h);
	uint64_t now = smolov_rfb_ns();

	if (!o || w <= 0 || h <= 0)
		return 0;
	if (w != g->fw || h != g->fh) {
		if (smolrfb_resize(g->rfb, w, h, o) != 0) {
			smolov_fix_size(g->ov, g->fw, g->fh);
			g->fixed_ns = now;
			return 1;
		}
		g->fw = w;
		g->fh = h;
		g->have_prev = 0;
	}
	smolrfb_framebuffer(g->rfb, o);
	if ((size_t)w * (size_t)h > g->pcap) {
		free(g->prev);
		g->pcap = (size_t)w * (size_t)h;
		g->prev = (uint32_t *)malloc(g->pcap * 4);
		g->have_prev = 0;
		if (!g->prev) {
			g->pcap = 0;
			smolrfb_damage_all(g->rfb);
			return 0;
		}
	}
	/* Only the rows that changed: a whole raw frame is a megabyte or
	   two, and the sound queues behind it */
	for (y = 0; y <= h; y++) {
		int ch = y < h && (!g->have_prev ||
				   memcmp(o + (size_t)y * w, g->prev + (size_t)y * w, (size_t)w * 4));

		if (ch && y0 < 0)
			y0 = y;
		if (!ch && y0 >= 0) {
			smolrfb_damage(g->rfb, 0, y0, w, y - y0);
			y0 = -1;
		}
	}
	memcpy(g->prev, o, (size_t)w * (size_t)h * 4);
	g->have_prev = 1;
	/* held at a viewer's size: try again now and then, it may have gone */
	if (g->fixed_ns && now - g->fixed_ns > 2000000000ull) {
		g->fixed_ns = 0;
		smolov_fix_size(g->ov, 0, 0);
	}
	return 0;
}

#endif
