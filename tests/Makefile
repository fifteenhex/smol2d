include ../toolchain.mk

CFLAGS += -I../include -Wall -Wextra -O2

DRM_BACKEND = ../libsmol2ddrm/libsmol2ddrm.a

TESTS = smol2d_test smol2ddrm_test

all: $(TESTS)

smol2d_test: smol2d_test.c ../include/smol2d.h
	$(CC) $(CFLAGS) -o $@ $<

smol2ddrm_test: smol2ddrm_test.c ../include/smol2d.h $(DRM_BACKEND)
	$(CC) $(CFLAGS) -o $@ $< $(DRM_BACKEND)

# always asked, so a stale archive is rebuilt
.PHONY: $(DRM_BACKEND)
$(DRM_BACKEND):
	$(MAKE) -C ../libsmol2ddrm

# TEST_RUNNER runs a cross build's tests: TEST_RUNNER="qemu-m68k -L /usr/m68k-linux-gnu"
test: $(TESTS)
	$(TEST_RUNNER) ./smol2d_test
	$(TEST_RUNNER) ./smol2ddrm_test

clean:
	rm -f $(TESTS)
