include ../toolchain.mk
include ../nolibc.mk

# SMOLINPUTDIR: a smolinput other than the submodule
SMOLINPUTDIR ?= ../smolinput
# smoldrm and smolinput are submodules with warnings of their own; -isystem
# keeps them out of the way so that a warning in this backend is one worth
# reading.
CFLAGS += -I../include -isystem ../smoldrm -isystem $(SMOLINPUTDIR) -O2 -Wall -Wextra

# The 2D engine: libge, checked out next door or wherever LIBGEDIR says, is
# built into the backend. Without it the backend is the software paths only,
# which is a working backend and not an error.
LIBGEDIR ?= ../../libge

OBJS = src/smol2ddrm.o
NOLIBC_OBJS = src/smol2ddrm_nolibc.o

ifneq (,$(wildcard $(LIBGEDIR)/libge.c))
CFLAGS += -DSMOL2D_HAVE_GE -I$(LIBGEDIR)
OBJS += src/libge.o
NOLIBC_OBJS += src/libge_nolibc.o
else
$(warning no libge at $(LIBGEDIR), building the DRM backend without the GE)
endif

# The VEU is the SH-Mobile video engine, which is on the chip rather than
# checked out next door, so ask the compiler what it is building for. It is
# only ever used when SMOL2D_VEU is set in the environment: on an SH7724 it
# is four times slower than the processor at the same stretch, and is here
# for leaving the CPU free rather than for speed.
ifneq (,$(filter sh%,$(shell $(CC) -dumpmachine 2>/dev/null)))
CFLAGS += -DSMOL2D_HAVE_VEU
OBJS += src/veu.o
NOLIBC_OBJS += src/veu_nolibc.o
endif

ARCHIVES = libsmol2ddrm.a

NOLIBC_ARCHIVE = libsmol2ddrm_nolibc.a

ifdef NOLIBCDIR
ARCHIVES += $(NOLIBC_ARCHIVE)
endif

all: $(ARCHIVES)

libsmol2ddrm.a: $(OBJS)
	$(AR) rcs $@ $^

src/smol2ddrm.o: src/smol2ddrm.c ../smoldrm/smoldrm.h $(SMOLINPUTDIR)/smolinput.h \
		../include/smol2d.h src/veu.h

src/veu.o: src/veu.c src/veu.h

src/libge.o: $(LIBGEDIR)/libge.c $(LIBGEDIR)/libge.h $(LIBGEDIR)/mstar_ge.h
	$(CC) $(CFLAGS) -c -o $@ $<

$(NOLIBC_ARCHIVE): $(NOLIBC_OBJS)
	$(AR) rcs $@ $^

src/smol2ddrm_nolibc.o: src/smol2ddrm.c ../smoldrm/smoldrm.h $(SMOLINPUTDIR)/smolinput.h \
		../include/smol2d.h src/veu.h
	$(CC) $(NOLIBC_CFLAGS) $(CFLAGS) -c -o $@ $<

src/veu_nolibc.o: src/veu.c src/veu.h
	$(CC) $(NOLIBC_CFLAGS) $(CFLAGS) -c -o $@ $<

src/libge_nolibc.o: $(LIBGEDIR)/libge.c $(LIBGEDIR)/libge.h $(LIBGEDIR)/mstar_ge.h
	$(CC) $(NOLIBC_CFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -f libsmol2ddrm.a $(NOLIBC_ARCHIVE) src/*.o
