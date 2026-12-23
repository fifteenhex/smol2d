# The overlay on its own: the library, and smolov_test, which composes it
# over a made-up machine and writes what it looks like.
#
#	make LVGLDIR=/path/to/lvgl          (default: ../../lvgl)
#	make check                          the scripted test, PNGs in test-out/

SMOL2DDIR := ..
LVGLDIR ?= $(wildcard ../../lvgl)
ifeq ($(LVGLDIR),)
$(error Pass LVGLDIR with the path to an LVGL v9.5 tree)
endif
SMOLOV_BUILD := build

all: smolov_test

include smolov.mk

smolov_test: smolov_test.c smolov.h $(SMOLOV_LIB)
	$(CC) -O2 -g -Wall -Wextra $(SMOLOV_CPPFLAGS) -o $@ $< $(SMOLOV_LIB) -lm

check: smolov_test
	./smolov_test test-out

clean:
	rm -rf build smolov_test test-out

.PHONY: all check clean
