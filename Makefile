# make KDIR=~/linux-5.15.163
obj-m := sbpipe.o sbpipe_bug_sleep.o sbpipe_bug_nolock.o
KDIR ?= /lib/modules/$(shell uname -r)/build

all: modules tests/sbtest

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

tests/sbtest: tests/sbtest.c
	$(CC) -O2 -Wall -Wextra -static -pthread -o $@ $<

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean
	rm -f tests/sbtest

.PHONY: all modules clean
