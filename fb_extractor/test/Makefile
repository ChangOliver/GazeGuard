# Tests and measurement tools for the capture module.
#
#   make detile          the X-tile copy in kernel.c is correct, and matches
#                        the original byte-by-byte detile (no root needed)
#   make latency_probe   builds the mitigation latency probe; running it
#                        needs the module loaded (see latency_probe.cpp)
#
# The code under test is extracted from, or included from, the real sources
# at build time, not copied here.

CXX ?= g++
CC  ?= gcc
CV  := $(shell pkg-config --cflags --libs opencv4)
LUT := ../../Combined/inverseGammaLUT.bin

all: detile latency_probe

detile_test.c: detile_shim.h detile_main.c ../kernel.c
	{ cat detile_shim.h; \
	  sed -n '/^#define INTEL_TILE_X_WIDTH/,/^#define INTEL_TILE_Y_HEIGHT/p' ../kernel.c; \
	  sed -n '/^enum intel_tiling {/,/^};/p' ../kernel.c; \
	  sed -n '/^static inline unsigned int tile_offset_x/,/^static enum intel_tiling detect_intel_tiling/p' ../kernel.c | sed '$$d'; \
	  sed -n '/^static int convert_tiled_to_linear/,/^}/p' ../kernel.c; \
	  sed -n '/^static int copy_x_tiled_pages/,/^}/p' ../kernel.c; \
	  cat detile_main.c; } > $@

detile_test: detile_test.c
	$(CC) -O2 -fno-tree-vectorize -Wall -Wno-unused-function $< -o $@

detile: detile_test
	./detile_test

gate_detector_nomain.cpp: ../../flip_gate/gate_detector.cpp
	sed 's/^int main(int argc, char\* argv\[\]) {/int gate_main(int argc, char* argv[]) {/' $< > $@

latency_probe: latency_probe.cpp gate_detector_nomain.cpp
	$(CXX) -O3 -std=c++17 -I../../flip_gate -DLUT_PATH='"$(LUT)"' $< -o $@ $(CV) -lpthread

clean:
	rm -f detile_test detile_test.c latency_probe gate_detector_nomain.cpp

.PHONY: all detile clean
