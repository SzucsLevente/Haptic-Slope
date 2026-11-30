obj-m := bcm5974_haptic.o

KVER ?= $(shell uname -r)
KDIR ?= /lib/modules/$(KVER)/build

all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

install: all
	install -Dm644 bcm5974_haptic.ko /lib/modules/$(KVER)/extra/bcm5974_haptic.ko
	depmod -a $(KVER)
