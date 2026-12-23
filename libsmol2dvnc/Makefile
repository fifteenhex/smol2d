include ../toolchain.mk

# smolrfb, the RFB server this backend is a display on: a header library,
# checked out next door or wherever SMOLRFBDIR says (fpgaslop carries one as
# a submodule).
SMOLRFBDIR ?= ../../smolrfb

ifeq (,$(wildcard $(SMOLRFBDIR)/smolrfb.h))
$(error no smolrfb at $(SMOLRFBDIR): pass SMOLRFBDIR)
endif

CFLAGS += -I../include -I$(SMOLRFBDIR) -O2 -Wall -Wextra

libsmol2dvnc.a: src/smol2dvnc.o
	$(AR) rcs $@ $^

src/smol2dvnc.o: src/smol2dvnc.c ../include/smol2d.h ../include/smol2d_keys.h \
		$(SMOLRFBDIR)/smolrfb.h $(SMOLRFBDIR)/smolrfb_audio.h

clean:
	rm -f libsmol2dvnc.a src/*.o
