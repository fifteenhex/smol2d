// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * smolov_show.c - the composed frame onto a smol2d display. Apart from
 * smolov.c so that a program that never calls it (smolov_test) needs no
 * smol2d backend to link.
 */
#ifndef NOLIBC
#include <stdint.h>
#include <time.h>
#endif

#include <smol2d.h>

#include "smolov.h"

static uint64_t show_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

int smolov_show(struct smolov *ov, void *s2d)
{
	static uint64_t fixed_at;	/* when the frame was held at the display's size */
	struct smol2d_tex *bb = smol2d_getbackbuffer(s2d);
	const uint32_t *out;
	uint64_t now = show_ms();
	int w, h, rc;

	out = smolov_output(ov, &w, &h);
	if (!bb || !out)
		return -1;
	if ((unsigned int)w != bb->w || (unsigned int)h != bb->h) {
		if (smol2d_resize(s2d, (unsigned int)w, (unsigned int)h) != 0) {
			/* it cannot follow: the frame is held at what it has */
			smolov_fix_size(ov, (int)bb->w, (int)bb->h);
			fixed_at = now;
			smolov_recompose(ov);
			out = smolov_output(ov, &w, &h);
		}
		bb = smol2d_getbackbuffer(s2d);
		if ((unsigned int)w != bb->w || (unsigned int)h != bb->h)
			return -1;
	}
	smol2d_tex_load(s2d, bb, (const uint8_t *)out);
	rc = smol2d_present(s2d);
	/* held at a display's size: try again now and then, it may follow now
	   (the VNC viewer that could not has gone) */
	if (fixed_at && now - fixed_at > 2000) {
		fixed_at = 0;
		smolov_fix_size(ov, 0, 0);
	}
	return rc;
}
