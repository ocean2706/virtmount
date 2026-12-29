CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -pthread -I../vdsk-specs
LDFLAGS ?= -pthread

all: vdsk-ublkd

vdsk-ublkd: vdsk_ublkd.c ../vdsk-specs/vdsk_format.h
	$(CC) $(CFLAGS) -o $@ vdsk_ublkd.c $(LDFLAGS)

test: vdsk-ublkd
	bash test_ublkd.sh

clean:
	rm -f vdsk-ublkd

.PHONY: all test clean
