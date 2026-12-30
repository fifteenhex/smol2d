include ../toolchain.mk
include ../nolibc.mk

# -isystem keeps the submodules' own warnings out of this backend's build
CFLAGS += -I../include -isystem ../smoldrm -isystem ../smolinput -O2 -Wall -Wextra

SRCS = smol2ddrm.c surface.c scale.c

# The SigmaStar 2D engine, through libge: the submodule, a checkout next door,
# or wherever LIBGEDIR says. Without it the backend draws in software.
LIBGEDIR ?= $(patsubst %/libge.c,%,$(firstword $(wildcard ../libge/libge.c ../../libge/libge.c)))
ifneq (,$(wildcard $(LIBGEDIR)/libge.c))
CFLAGS += -DSMOL2D_HAVE_GE -I$(LIBGEDIR)
SRCS += ge.c
LIBGE_OBJ = src/libge.o
LIBGE_NOLIBC_OBJ = src/libge_nolibc.o
else
$(warning no libge at $(LIBGEDIR), building the DRM backend without the GE)
endif

# The SH-Mobile VEU, for SH targets only
ifneq (,$(filter sh%,$(shell $(CC) -dumpmachine 2>/dev/null)))
CFLAGS += -DSMOL2D_HAVE_VEU
SRCS += veu.c
endif

OBJS = $(SRCS:%.c=src/%.o) $(LIBGE_OBJ)
NOLIBC_OBJS = $(SRCS:%.c=src/%_nolibc.o) $(LIBGE_NOLIBC_OBJ)
HDRS = src/drm_backend.h src/veu.h ../include/smol2d.h ../include/smol2d_keys.h \
       ../smoldrm/smoldrm.h ../smolinput/smolinput.h

ARCHIVES = libsmol2ddrm.a
ifdef NOLIBCDIR
ARCHIVES += libsmol2ddrm_nolibc.a
endif

all: $(ARCHIVES)

libsmol2ddrm.a: $(OBJS)
	$(AR) rcs $@ $^

libsmol2ddrm_nolibc.a: $(NOLIBC_OBJS)
	$(AR) rcs $@ $^

src/%.o: src/%.c $(HDRS)
	$(CC) $(CFLAGS) -c -o $@ $<

src/%_nolibc.o: src/%.c $(HDRS)
	$(CC) $(NOLIBC_CFLAGS) $(CFLAGS) -c -o $@ $<

src/libge.o: $(LIBGEDIR)/libge.c $(LIBGEDIR)/libge.h $(LIBGEDIR)/mstar_ge.h
	$(CC) $(CFLAGS) -c -o $@ $<

src/libge_nolibc.o: $(LIBGEDIR)/libge.c $(LIBGEDIR)/libge.h $(LIBGEDIR)/mstar_ge.h
	$(CC) $(NOLIBC_CFLAGS) $(CFLAGS) -c -o $@ $<

clean:
	rm -f libsmol2ddrm.a libsmol2ddrm_nolibc.a src/*.o

.PHONY: all clean
