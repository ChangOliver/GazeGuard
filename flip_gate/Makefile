obj-m += flip_gate.o

KDIR := /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

all: module gate_detector

module:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

gate_detector: gate_detector.cpp flip_gate_uapi.h ../Combined/combined_prism.cpp
	g++ -O3 -std=c++17 gate_detector.cpp -o gate_detector \
	    $$(pkg-config --cflags --libs opencv4) -lpthread

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
	rm -f gate_detector

.PHONY: all module clean
