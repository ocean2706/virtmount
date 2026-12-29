CC ?= cc
CFLAGS ?= -O2 -Wall -Wextra -pthread -I../vdsk-specs
LDFLAGS ?= -pthread

all: vdsk-vhost-user-blk

vdsk-vhost-user-blk: vdsk_vhost_blk.c ../vdsk-specs/vdsk_format.h
	$(CC) $(CFLAGS) -o $@ vdsk_vhost_blk.c $(LDFLAGS)

test: vdsk-vhost-user-blk
	bash test_vhost_blk.sh

clean:
	rm -f vdsk-vhost-user-blk

.PHONY: all test clean
