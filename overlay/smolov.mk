# smolov.mk - the overlay and the LVGL it draws with, for a host program's
# Makefile to include:
#
#	SMOL2DDIR := ../smol2d          # this checkout
#	LVGLDIR   := ../lvgl            # an LVGL v9.5 tree (/workspace/git/lvgl.git)
#	SMOLOV_BUILD := build/smolov    # where the objects go
#	include $(SMOL2DDIR)/overlay/smolov.mk
#
#	prog: prog.o $(SMOLOV_LIB) $(SMOLOV_VNC)
#		$(CC) -o $@ prog.o $(SMOLOV_LIB) $(SMOLOV_VNC) -lm
#
# and compile the program's own sources with $(SMOLOV_CPPFLAGS). The display
# is a smol2d backend, and which one is the link's choice: $(SMOLOV_VNC) is
# libsmol2dvnc (on smolrfb: smol2d's submodule, or SMOLRFBDIR), $(SMOLOV_SDL) with
# $(SMOLOV_SDL_LIBS) is libsmol2dsdl, a window. The overlay
# is built for the host's C library, like the tools that use it; LVGL's
# sources are compiled here, into SMOLOV_BUILD, rather than by anything in
# the LVGL tree, which stays untouched. lv_conf.h is the overlay's own.

SMOLOV_DIR := $(SMOL2DDIR)/overlay
SMOLRFBDIR ?= $(SMOL2DDIR)/smolrfb
SMOLOV_BUILD ?= build/smolov
SMOLOV_CC ?= $(CC)
SMOLOV_CFLAGS ?= -O2 -g

SMOLOV_CPPFLAGS := -I$(SMOLOV_DIR) -I$(SMOL2DDIR)/include -I$(LVGLDIR) \
	-DLV_CONF_INCLUDE_SIMPLE

# Everything under src except what lv_conf.h cannot turn on anyway: the
# window-system drivers, the third party decoders and engines, and the
# other GPUs' draw units. What is left is mostly guarded by LV_USE_* and
# compiles to nothing.
SMOLOV_LVGL_SRC := $(patsubst $(LVGLDIR)/%,%,$(wildcard $(LVGLDIR)/src/*.c \
	$(LVGLDIR)/src/*/*.c $(LVGLDIR)/src/*/*/*.c $(LVGLDIR)/src/*/*/*/*.c))
SMOLOV_LVGL_SRC := $(filter-out src/drivers/% src/libs/% src/others/xml/% \
	src/others/test/% src/debugging/test/% src/draw/nema_gfx/% src/draw/nxp/% \
	src/draw/vg_lite/% src/draw/opengles/% src/draw/renesas/% src/draw/sdl/% \
	src/draw/dma2d/% src/draw/espressif/% src/draw/eve/% src/draw/nanovg/% \
	src/draw/sw/arm2d/% src/draw/sw/blend/arm2d/% src/draw/sw/blend/helium/% \
	src/draw/sw/blend/neon/% src/draw/sw/blend/riscv_v/%,$(SMOLOV_LVGL_SRC))

SMOLOV_OBJS := $(SMOLOV_BUILD)/smolov.o $(SMOLOV_BUILD)/smolov_show.o \
	$(addprefix $(SMOLOV_BUILD)/lvgl/,$(SMOLOV_LVGL_SRC:.c=.o))
SMOLOV_LIB := $(SMOLOV_BUILD)/libsmolov.a

$(SMOLOV_BUILD)/smolov.o: $(SMOLOV_DIR)/smolov.c $(SMOLOV_DIR)/smolov.h \
		$(SMOLOV_DIR)/lv_conf.h $(SMOL2DDIR)/include/smol2d.h \
		$(SMOL2DDIR)/include/smol2d_keys.h
	@mkdir -p $(dir $@)
	$(SMOLOV_CC) $(SMOLOV_CFLAGS) -Wall -Wextra -Wno-format-truncation $(SMOLOV_CPPFLAGS) -c -o $@ $<

$(SMOLOV_BUILD)/smolov_show.o: $(SMOLOV_DIR)/smolov_show.c $(SMOLOV_DIR)/smolov.h \
		$(SMOL2DDIR)/include/smol2d.h
	@mkdir -p $(dir $@)
	$(SMOLOV_CC) $(SMOLOV_CFLAGS) -Wall -Wextra $(SMOLOV_CPPFLAGS) -c -o $@ $<

# Vendored code: -Wall only, its unused-parameter noise is not ours to fix
$(SMOLOV_BUILD)/lvgl/%.o: $(LVGLDIR)/%.c $(SMOLOV_DIR)/lv_conf.h
	@mkdir -p $(dir $@)
	@$(SMOLOV_CC) $(SMOLOV_CFLAGS) -w $(SMOLOV_CPPFLAGS) -c -o $@ $<

# the backends, built here with the same flags
SMOLOV_VNC := $(SMOLOV_BUILD)/smol2dvnc.o
$(SMOLOV_VNC): $(SMOL2DDIR)/libsmol2dvnc/src/smol2dvnc.c $(SMOL2DDIR)/include/smol2d.h \
		$(SMOL2DDIR)/include/smol2d_keys.h
	@test -f $(SMOLRFBDIR)/smolrfb.h || { echo "smolov.mk: no smolrfb at $(SMOLRFBDIR):"; \
	  echo "  git -C $(SMOL2DDIR) submodule update --init smolrfb, or pass SMOLRFBDIR"; exit 1; }
	@mkdir -p $(dir $@)
	$(SMOLOV_CC) $(SMOLOV_CFLAGS) -Wall -Wextra -I$(SMOL2DDIR)/include -I$(SMOLRFBDIR) -c -o $@ $<

SMOLOV_SDL := $(SMOLOV_BUILD)/smol2dsdl.o $(SMOLOV_BUILD)/smol2dsdl_show.o
SMOLOV_SDL_LIBS = $(shell pkg-config --libs sdl3)
$(SMOLOV_BUILD)/smol2dsdl.o: $(SMOL2DDIR)/libsmol2dsdl/src/smol2dsdl.c $(SMOL2DDIR)/include/smol2d.h
	@mkdir -p $(dir $@)
	$(SMOLOV_CC) $(SMOLOV_CFLAGS) -Wall -I$(SMOL2DDIR)/include $(shell pkg-config --cflags sdl3) -c -o $@ $<
$(SMOLOV_BUILD)/smol2dsdl_show.o: $(SMOL2DDIR)/libsmol2dsdl/src/show.c
	@mkdir -p $(dir $@)
	$(SMOLOV_CC) $(SMOLOV_CFLAGS) -Wall -I$(SMOL2DDIR)/include $(shell pkg-config --cflags sdl3) -c -o $@ $<

$(SMOLOV_LIB): $(SMOLOV_OBJS)
	@rm -f $@
	@$(AR) rcs $@ $^
	@echo "  AR      $@"
