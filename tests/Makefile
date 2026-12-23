include ../toolchain.mk

CFLAGS += -I../include -Wall -Wextra -O2

DRM_BACKEND = ../libsmol2ddrm/libsmol2ddrm.a

TESTS = smol2d_test smol2ddrm_test

all: $(TESTS)

smol2d_test: smol2d_test.c ../include/smol2d.h
	$(CC) $(CFLAGS) -o $@ $<

smol2ddrm_test: smol2ddrm_test.c ../include/smol2d.h $(DRM_BACKEND)
	$(CC) $(CFLAGS) -o $@ $< $(DRM_BACKEND)

$(DRM_BACKEND):
	$(MAKE) -C ../libsmol2ddrm

test: $(TESTS)
	./smol2d_test
	./smol2ddrm_test

clean:
	rm -f $(TESTS)
