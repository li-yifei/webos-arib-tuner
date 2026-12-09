ifeq ($(origin CC),default)
CC := zig cc -target arm-linux-gnueabi.2.28
endif
CFLAGS ?= -O2 -Wall -Wextra
LDFLAGS ?= -ldl -lpthread

.PHONY: all clean

all: lg-acas-dec

lg-acas-dec: lg-acas-dec.c
	$(CC) $(CFLAGS) $< $(LDFLAGS) -o $@

clean:
	rm -f lg-acas-dec
