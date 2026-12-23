NOLIBC_CFLAGS = -nostdlib -include $(NOLIBCDIR)/nolibc.h
NOLIBC_LDFLAGS = -nostdlib -static

# Cross builds need the target's kernel UAPI headers: the DRM backend reaches for
# <drm/drm.h> and nolibc itself for <linux/*>, and the host's copies are the
# wrong architecture. UAPIDIR may be a space separated list, as elsewhere in the
# smol* projects.
#
#   make ARCH=arm INSTALL_HDR_PATH=/tmp/uapi headers_install
ifdef UAPIDIR
NOLIBC_CFLAGS += $(addprefix -I,$(UAPIDIR))
endif
