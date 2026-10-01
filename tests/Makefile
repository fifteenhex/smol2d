include ../toolchain.mk

CFLAGS += -I../include -Wall -Wextra -O2

TESTS = smol2d_test

all: $(TESTS)

$(TESTS): %: %.c ../include/smol2d.h
	$(CC) $(CFLAGS) -o $@ $<

test: $(TESTS)
	./smol2d_test

clean:
	rm -f $(TESTS)
