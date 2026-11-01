include ../toolchain.mk

# smol2d on smolnvda: the card does the stretch.
#
#   make SMOLNVDA=/path/to/smolnvda
#
# smoldrm, smolinput and smolnvda are headers with warnings of their own, so
# -isystem keeps them quiet and a warning in this backend stays one worth
# reading.

SMOLNVDA ?= $(firstword $(wildcard ../../smolnvda /home/clanker/smolnvda))

CFLAGS += -I../include -isystem ../smoldrm -isystem ../smolinput \
	  -isystem $(SMOLNVDA) -O2 -Wall -Wextra -Wno-unused-parameter

# -Wno-unused-parameter: the tail of this file is the part of smol2d's API
# this backend does not implement, and a stub that returns -ENOSYS uses none
# of its arguments.

OBJS = src/smol2dnvda.o
ARCHIVES = libsmol2dnvda.a

ifeq (,$(SMOLNVDA))
$(error no smolnvda found - set SMOLNVDA=/path/to/smolnvda)
endif

all: $(ARCHIVES)

libsmol2dnvda.a: $(OBJS)
	$(AR) rcs $@ $^

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

clean:
	rm -f $(OBJS) $(ARCHIVES)

.PHONY: all clean
