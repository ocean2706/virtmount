CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -I../vdsk-specs

.PHONY: all clean

all: vdsk-dm

vdsk-dm: vdsk_dm.c ../vdsk-specs/vdsk_format.h
	$(CC) $(CFLAGS) -o vdsk-dm vdsk_dm.c

clean:
	rm -f vdsk-dm
