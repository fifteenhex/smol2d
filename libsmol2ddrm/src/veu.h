/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef _SMOL2D_VEU_H
#define _SMOL2D_VEU_H

#ifndef NOLIBC
#include <stdint.h>
#include <stddef.h>
#endif

/*
 * The VEU: the scaler and colour converter in Renesas SH-Mobile parts, driven
 * from userspace through UIO. It is a DMA engine, so buffers are named by
 * physical address: its own contiguous memory comes with the UIO device, and
 * a DRM scan-out buffer's address is read from debugfs.
 */

struct veu;

/* NULL when there is no VEU, or nothing that can drive it */
struct veu *veu_open(void);
void veu_close(struct veu *v);

/*
 * A slice of the engine's contiguous memory, for a picture the CPU writes and
 * the engine reads. NULL when there is not enough.
 */
void *veu_staging(struct veu *v, size_t bytes, uint32_t *phys);

/*
 * RGB565 in, RGB565 out, scaled; strides in bytes. The ratio is from the whole
 * picture (sw,sh -> dw,dh); drows is how many output rows to produce, 0 for
 * all of them.
 */
int veu_start(struct veu *v, uint32_t src, unsigned int sw, unsigned int sh,
	      unsigned int sstride, uint32_t dst, unsigned int dw,
	      unsigned int dh, unsigned int dstride, unsigned int drows);

/* 0 once the last job has finished, -1 if the engine never finished it */
int veu_wait(struct veu *v);

/* A DRM framebuffer's physical address, from debugfs; 0 if not found */
uint32_t veu_fb_phys(unsigned int card, uint32_t fbid);

#endif /* _SMOL2D_VEU_H */
