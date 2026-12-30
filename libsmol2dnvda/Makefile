include ../toolchain.mk

# smol2d on smolnvda: the card does the stretch.
#
#   make SMOLNVDA=/path/to/smolnvda
#
# -isystem: the smoldrm, smolinput and smolnvda headers have warnings of
# their own.

SMOLNVDA ?= $(wildcard ../../smolnvda)

CFLAGS += -I../include -isystem ../smoldrm -isystem ../smolinput \
	  -isystem $(SMOLNVDA) -O2 -Wall -Wextra -Wno-unused-parameter

# -Wno-unused-parameter: the stubs for the part of smol2d's API this backend
# does not implement use none of their arguments.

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
