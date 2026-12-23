// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * The VEU, driven through UIO.
 *
 * Register names and the shape of a job come from the kernel's sh_veu driver,
 * which was removed in 2024; the hardware did not go anywhere.  Starting a job
 * and waiting for it are separate calls here, so a caller can do something
 * else in between.
 *
 * Nothing here is SH-Mobile specific beyond the register offsets - the same
 * code runs the VEU in any of the parts that have one.
 */

#ifndef NOLIBC
#include <fcntl.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <stdbool.h>

#include "veu.h"

#define VEU_STR		0x00	/* start */
#define VEU_SWR		0x10	/* source line length, bytes */
#define VEU_SSR		0x14	/* source size, w | h << 16 */
#define VEU_SAYR	0x18	/* source address */
#define VEU_SACR	0x1c	/* source chroma address */
#define VEU_BSSR	0x20	/* bundle mode */
#define VEU_EDWR	0x30	/* destination line length, bytes */
#define VEU_DAYR	0x34	/* destination address */
#define VEU_DACR	0x38	/* destination chroma address */
#define VEU_TRCR	0x50	/* transform control */
#define VEU_RFCR	0x54	/* resize ratios */
#define VEU_RFSR	0x58	/* resize clip */
#define VEU_SWPR	0x94	/* byte order */
#define VEU_EIER	0xa0	/* interrupt enable */
#define VEU_EVTR	0xa4	/* interrupt status */
#define VEU_STAR	0xb0	/* busy */
#define VEU_BSRR	0xb4	/* reset */

/*
 * The pair that make it a straight scale: no colour conversion (the engine is
 * YCbCr inside and every other setting sends the picture through a matrix and
 * back), and no swapping, which is what RGB565 in memory already is.  Found by
 * asking the hardware: at 1:1 these are the settings that give back exactly
 * the pixels that went in.
 */
#define VEU_TRCR_COPY	0
#define VEU_SWPR_COPY	0

#define VEU_REGS_SIZE	4096

/* how long to wait on the interrupt before asking the engine directly */
#define VEU_WAIT_MS	200

struct veu {
	int fd;
	volatile uint32_t *regs;
	uint8_t *mem;
	uint32_t mem_phys;
	size_t mem_size;
	size_t mem_used;
	bool running;
};

static struct veu veu_one;

static void veu_write(struct veu *v, unsigned int reg, uint32_t val)
{
	v->regs[reg / 4] = val;
}

static uint32_t veu_read(const struct veu *v, unsigned int reg)
{
	return v->regs[reg / 4];
}

/* read a small file, NUL terminate, return the length or -1 */
static int slurp(const char *path, char *buf, size_t len)
{
	int fd, got;

	fd = open(path, O_RDONLY);
	if (fd < 0)
		return -1;

	got = read(fd, buf, len - 1);
	close(fd);
	if (got < 0)
		return -1;

	buf[got] = '\0';

	return got;
}

static unsigned long parse_hex(const char *s)
{
	unsigned long v = 0;

	while (*s == ' ' || *s == '\t')
		s++;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
		s += 2;

	for (; *s; s++) {
		unsigned int d;

		if (*s >= '0' && *s <= '9')
			d = *s - '0';
		else if (*s >= 'a' && *s <= 'f')
			d = *s - 'a' + 10;
		else if (*s >= 'A' && *s <= 'F')
			d = *s - 'A' + 10;
		else
			break;
		v = (v << 4) | d;
	}

	return v;
}

/* /dev/uioN for the first device called name, or -1 */
static int uio_find(const char *name, unsigned int *index)
{
	char path[64], buf[64], dev[16];
	unsigned int i;

	for (i = 0; i < 32; i++) {
		int n = 0;

		/* no snprintf in every environment this builds in */
		path[0] = '\0';
		strcat(path, "/sys/class/uio/uio");
		n = strlen(path);
		if (i < 10) {
			path[n++] = '0' + i;
		} else {
			path[n++] = '0' + i / 10;
			path[n++] = '0' + i % 10;
		}
		path[n] = '\0';
		strcat(path, "/name");

		if (slurp(path, buf, sizeof(buf)) < 0)
			continue;
		if (strncmp(buf, name, strlen(name)))
			continue;

		dev[0] = '\0';
		strcat(dev, "/dev/uio");
		n = strlen(dev);
		if (i < 10) {
			dev[n++] = '0' + i;
		} else {
			dev[n++] = '0' + i / 10;
			dev[n++] = '0' + i % 10;
		}
		dev[n] = '\0';

		*index = i;
		return open(dev, O_RDWR);
	}

	return -1;
}

static int uio_map_info(unsigned int uio, unsigned int map, const char *what,
			unsigned long *out)
{
	char path[80], buf[32];
	int n;

	path[0] = '\0';
	strcat(path, "/sys/class/uio/uio");
	n = strlen(path);
	path[n++] = '0' + uio;
	path[n] = '\0';
	strcat(path, "/maps/map");
	n = strlen(path);
	path[n++] = '0' + map;
	path[n] = '\0';
	strcat(path, "/");
	strcat(path, what);

	if (slurp(path, buf, sizeof(buf)) < 0)
		return -1;

	*out = parse_hex(buf);

	return 0;
}

struct veu *veu_open(void)
{
	struct veu *v = &veu_one;
	unsigned long phys = 0, size = 0;
	unsigned int uio = 0;
	void *p;

	if (v->regs)
		return v;			/* already open */

	v->fd = uio_find("VEU3F0", &uio);
	if (v->fd < 0)
		return NULL;

	if (uio_map_info(uio, 1, "addr", &phys) ||
	    uio_map_info(uio, 1, "size", &size) || !phys || !size)
		goto fail;

	/*
	 * Never block on the interrupt: a missed one would wedge the frame
	 * loop for good, and the engine's own busy bit is always there to
	 * ask. poll() does the waiting, reads only drain what has arrived.
	 */
	fcntl(v->fd, F_SETFL, fcntl(v->fd, F_GETFL, 0) | O_NONBLOCK);

	p = mmap(NULL, VEU_REGS_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
		 v->fd, 0);
	if (p == MAP_FAILED)
		goto fail;
	v->regs = p;

	/* UIO maps are selected by the offset: one page per map index */
	p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, v->fd, 4096);
	if (p == MAP_FAILED)
		goto fail;

	v->mem = p;
	v->mem_phys = (uint32_t)phys;
	v->mem_size = size;
	v->mem_used = 0;
	v->running = false;

	return v;
fail:
	if (v->regs)
		munmap((void *)v->regs, VEU_REGS_SIZE);
	v->regs = NULL;
	close(v->fd);
	v->fd = -1;

	return NULL;
}

void veu_close(struct veu *v)
{
	if (!v || !v->regs)
		return;

	if (v->running)
		veu_wait(v);

	munmap(v->mem, v->mem_size);
	munmap((void *)v->regs, VEU_REGS_SIZE);
	close(v->fd);
	v->regs = NULL;
	v->fd = -1;
}

void *veu_staging(struct veu *v, size_t bytes, uint32_t *phys)
{
	size_t off = (v->mem_used + 1023) & ~(size_t)1023;

	if (!v || !v->mem || off + bytes > v->mem_size)
		return NULL;

	v->mem_used = off + bytes;
	*phys = v->mem_phys + (uint32_t)off;

	return v->mem + off;
}

/*
 * The ratio is 12.12 fixed point, worked out the way the kernel driver did:
 * from the span between the first and last pixel rather than the count, and
 * rounded away from the edge so the last output pixel still has a source.
 */
static void veu_ratio(unsigned int in, unsigned int out, uint32_t *mant,
		      uint32_t *frac)
{
	uint32_t fixpoint;

	*mant = 0;
	*frac = 0;
	if (in == out)
		return;

	fixpoint = (4096 * (in - 1)) / (out + 1);
	*mant = fixpoint / 4096;
	*frac = fixpoint - (*mant * 4096);
	if (*frac & 0x07) {
		*frac &= ~0x07u;
		if (out > in)
			*frac -= 8;
		else
			*frac += 8;
	}
}

int veu_start(struct veu *v, uint32_t src, unsigned int sw, unsigned int sh,
	      unsigned int sstride, uint32_t dst, unsigned int dw,
	      unsigned int dh, unsigned int dstride, unsigned int drows)
{
	uint32_t hm, hf, vm, vf;

	if (!v || !v->regs || v->running)
		return -1;

	veu_ratio(sw, dw, &hm, &hf);
	veu_ratio(sh, dh, &vm, &vf);

	veu_write(v, VEU_BSRR, 0x100);			/* reset */

	veu_write(v, VEU_RFCR, (((vm << 12) | vf) << 16) | ((hm << 12) | hf));
	if (!drows || drows > dh)
		drows = dh;
	veu_write(v, VEU_RFSR, (drows << 16) | dw);

	veu_write(v, VEU_SWR, sstride);
	veu_write(v, VEU_SSR, sw | (sh << 16));
	veu_write(v, VEU_BSSR, 0);

	veu_write(v, VEU_EDWR, dstride);
	veu_write(v, VEU_SACR, 0);
	veu_write(v, VEU_DACR, 0);

	veu_write(v, VEU_SWPR, VEU_SWPR_COPY);
	veu_write(v, VEU_TRCR, VEU_TRCR_COPY);

	veu_write(v, VEU_SAYR, src);
	veu_write(v, VEU_DAYR, dst);

	veu_write(v, VEU_EIER, 1);			/* tell us when done */
	veu_write(v, VEU_STR, 1);

	v->running = true;

	return 0;
}


int veu_wait(struct veu *v)
{
	struct pollfd pfd;
	uint32_t count;
	int32_t arm = 1;

	if (!v || !v->regs)
		return -1;
	if (!v->running)
		return 0;

	/*
	 * Wait on the interrupt so the CPU is free while the engine works,
	 * but believe the hardware over the interrupt: poll() can time out,
	 * and an event that arrived before the wait has already been counted.
	 */
	pfd.fd = v->fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	poll(&pfd, 1, VEU_WAIT_MS);

	while (veu_read(v, VEU_STAR) & 1)
		;

	while (read(v->fd, &count, sizeof(count)) == (int)sizeof(count))
		;			/* drain, so the next wait is this job's */

	veu_write(v, VEU_EIER, 0);
	veu_write(v, VEU_STR, 0);
	veu_write(v, VEU_EVTR, veu_read(v, VEU_EVTR) & ~1u);

	/* uio_pdrv_genirq masks the line in its handler; put it back */
	if (write(v->fd, &arm, sizeof(arm)) != (int)sizeof(arm))
		;			/* nothing useful to do about it */

	v->running = false;

	return 0;
}

/*
 * The kernel prints a GEM object's address in debugfs, which is the only way
 * from here to a physical address: pagemap does not report these mappings,
 * since dma_mmap_wc() makes them VM_PFNMAP.
 */
uint32_t veu_fb_phys(unsigned int card, uint32_t fbid)
{
	static char buf[8192];
	char path[64], want[32];
	const char *p;
	int n;

	path[0] = '\0';
	strcat(path, "/sys/kernel/debug/dri/");
	n = strlen(path);
	path[n++] = '0' + (card % 10);
	path[n] = '\0';
	strcat(path, "/framebuffer");

	if (slurp(path, buf, sizeof(buf)) <= 0)
		return 0;

	/* find "framebuffer[<id>]:" and take the dma_addr under it */
	want[0] = '\0';
	strcat(want, "framebuffer[");
	n = strlen(want);
	if (fbid >= 100)
		want[n++] = '0' + (fbid / 100) % 10;
	if (fbid >= 10)
		want[n++] = '0' + (fbid / 10) % 10;
	want[n++] = '0' + fbid % 10;
	want[n] = '\0';
	strcat(want, "]:");

	p = strstr(buf, want);
	if (!p)
		return 0;

	p = strstr(p, "dma_addr=");
	if (!p)
		return 0;

	return (uint32_t)parse_hex(p + strlen("dma_addr="));
}
