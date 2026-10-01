include toolchain.mk

.PHONY: backends demos test clean

demos: backends
	$(MAKE) -C demos

backends:
ifdef HAVE_SDL
	$(MAKE) -C libsmol2dsdl
endif
	$(MAKE) -C libsmol2ddrm

# The helpers in the header, checked on the host; no display needed
test:
	$(MAKE) -C tests test

clean:
	$(MAKE) -C libsmol2dsdl clean
	$(MAKE) -C libsmol2ddrm clean
	$(MAKE) -C demos clean
	$(MAKE) -C tests clean
