ifeq ($(origin CC),default)
CC := zig cc -target arm-linux-gnueabi.2.28
endif
CFLAGS ?= -O2 -Wall -Wextra -Werror
LDFLAGS ?= -ldl

.PHONY: all clean

all: lg-isdb2k

lg-isdb2k: lg-isdb2k.c
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -f lg-isdb2k
