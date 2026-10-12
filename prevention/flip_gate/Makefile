obj-m += flip_gate.o

KDIR := /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

all: module gate_detector

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

# The detector lives in ../detector; built here too so one make builds both.
gate_detector:
	$(MAKE) -C ../detector

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	$(MAKE) -C ../detector clean

.PHONY: all module gate_detector clean
