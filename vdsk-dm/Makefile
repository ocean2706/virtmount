CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -I../vdsk-specs

.PHONY: all test test-qemu clean

all: vdsk-dm

vdsk-dm: vdsk_dm.c ../vdsk-specs/vdsk_format.h
	$(CC) $(CFLAGS) -o vdsk-dm vdsk_dm.c

test: vdsk-dm
	bash test_vdsk_dm.sh

test-qemu: vdsk-dm
	bash test_qemu_vdsk.sh

clean:
	rm -f vdsk-dm
