/* SPDX-License-Identifier: GPL-3.0-or-later */

#ifndef _SMOL2D_VEU_H
#define _SMOL2D_VEU_H

#ifndef NOLIBC
#include <stdint.h>
#include <stddef.h>
#endif

/*
 * The VEU: the scaler and colour converter in Renesas SH-Mobile parts, driven
 * from userspace through UIO the way the GE is on an MStar.  It is a DMA
 * engine, so everything it touches is named by its physical address: its own
 * contiguous memory comes with the UIO device, and the destination is a DRM
 * scan-out buffer, whose address the kernel prints in debugfs.
 *
 * Starting a job and waiting for it are separate calls, so a caller is free
 * to do something else in between; on an SH7724 there is nothing worth doing
 * there, for which see the note in the backend.
 */

struct veu;

/* NULL when there is no VEU, or nothing that can drive it */
struct veu *veu_open(void);
void veu_close(struct veu *v);

/*
 * A slice of the engine's own contiguous memory, for a picture the CPU writes
 * and the engine reads.  NULL when there is not that much of it.
 */
void *veu_staging(struct veu *v, size_t bytes, uint32_t *phys);

/*
 * RGB565 in, RGB565 out, scaled; strides in bytes.  The ratio comes from the
 * whole picture (sw,sh -> dw,dh), and drows says how many output rows to
 * actually produce, so a caller can hand the engine the top of a frame and
 * do the rest itself.  0 means all of it.
 */
int veu_start(struct veu *v, uint32_t src, unsigned int sw, unsigned int sh,
	      unsigned int sstride, uint32_t dst, unsigned int dw,
	      unsigned int dh, unsigned int dstride, unsigned int drows);

/* 0 once the last job has finished, -1 if the engine never finished it */
int veu_wait(struct veu *v);

/*
 * Where a DRM framebuffer is in memory, from debugfs.  0 when it cannot be
 * found, which is the signal to leave the hardware alone and do it in
 * software.
 */
uint32_t veu_fb_phys(unsigned int card, uint32_t fbid);

#endif /* _SMOL2D_VEU_H */
