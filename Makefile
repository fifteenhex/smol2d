include toolchain.mk

.PHONY: backends demos test clean

demos: backends
	$(MAKE) -C demos

# The VNC backend wants smolrfb, a header library: the submodule, or SMOLRFBDIR
SMOLRFBDIR ?= $(patsubst %/smolrfb.h,%,$(wildcard smolrfb/smolrfb.h))

backends:
ifdef HAVE_SDL
	$(MAKE) -C libsmol2dsdl
endif
	$(MAKE) -C libsmol2ddrm
ifneq ($(SMOLRFBDIR),)
	$(MAKE) -C libsmol2dvnc SMOLRFBDIR=$(abspath $(SMOLRFBDIR))
endif

# The helpers in the header, checked on the host; no display needed
test:
	$(MAKE) -C tests test

clean:
	$(MAKE) -C libsmol2dsdl clean
	$(MAKE) -C libsmol2ddrm clean
	rm -f libsmol2dvnc/libsmol2dvnc.a libsmol2dvnc/src/*.o
	$(MAKE) -C demos clean
	$(MAKE) -C tests clean
