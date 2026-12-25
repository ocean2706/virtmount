KDIR ?= /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

.PHONY: all modules tools clean

all: modules tools

modules:
	$(MAKE) -C $(KDIR) M=$(PWD)/kernel modules

tools:
	$(CC) -O2 -Wall -Wextra -Iinclude -I../qemu-code -o tools/vdlosetup tools/vdlosetup.c

clean:
	$(MAKE) -C $(KDIR) M=$(PWD)/kernel clean
	rm -f tools/vdlosetup
