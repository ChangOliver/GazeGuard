# Makefile for the VM / virtio-gpu per-frame DRM framebuffer extractor
obj-m += drm_fb_vm_extractor.o

drm_fb_vm_extractor-objs := kernel.o

KDIR := /lib/modules/$(shell uname -r)/build
PWD  := $(shell pwd)

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f *.order *.symvers

install: all
	sudo insmod drm_fb_vm_extractor.ko

uninstall:
	sudo rmmod drm_fb_vm_extractor

reload: uninstall clean all install

test:
	@cat /proc/drm_fb_pixels

.PHONY: all clean install uninstall reload test
