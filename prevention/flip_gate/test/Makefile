# Userspace tests for flip_gate. None of them needs root or the module.
#
#   make pace    the throttle guarantee, simulated with the module's own code
#   make equiv   the detector's core is PRISM's, and its per-frame output
#                matches the recorded reference (equiv_expected.txt)
#   make         both
#
# Both test the code as it is: the pieces under test are extracted from, or
# included from, the real sources at build time, not copied here.

CXX ?= g++
CC  ?= gcc
CV  := $(shell pkg-config --cflags --libs opencv4)
LUT := ../../detector/inverseGammaLUT.bin

all: pace equiv

# --- throttle simulation -------------------------------------------------
pace_sim.c: pace_sim_shim.h pace_sim_main.c ../flip_gate.c
	{ cat pace_sim_shim.h; \
	  sed -n '/^#define MIN_SPACING_MS/,/^#define MAX_SPACING_MS/p' ../flip_gate.c; \
	  grep '^static unsigned int spacing_ms = ' ../flip_gate.c; \
	  sed -n '/^#define WINDOW_N /,/^#define MAX_PACE_MS/p' ../flip_gate.c; \
	  echo 'static u64 tr_release[WINDOW_N], tr_frame_ns[WINDOW_N]; static unsigned int tr_head, tr_count;'; \
	  grep '^static unsigned int window_n = ' ../flip_gate.c; \
	  sed -n '/^static u64 notrace spacing_floor_ns/,/^}/p' ../flip_gate.c; \
	  sed -n '/^static u64 notrace ring_margin_ns/,/^}/p' ../flip_gate.c; \
	  sed -n '/^static u64 notrace spacing_gap_ns/,/^}/p' ../flip_gate.c; \
	  sed -n '/^static u64 notrace earliest_release/,/^}/p' ../flip_gate.c; \
	  cat pace_sim_main.c; } > $@

pace_sim: pace_sim.c
	$(CC) -O2 -Wall -Wno-unused-result $< -o $@

pace: pace_sim
	./pace_sim

# --- detection regression -------------------------------------------------
# detector.cpp with its main() renamed, so a test can call evaluate().
gate_detector_nomain.cpp: ../../detector/detector.cpp
	sed 's/^int main(int argc, char\* argv\[\]) {/int gate_main(int argc, char* argv[]) {/' $< > $@

equiv_gate: equiv_gate.cpp frames.h gate_detector_nomain.cpp ../flip_gate_uapi.h
	$(CXX) -O3 -std=c++17 -I../../detector -DLUT_PATH='"$(LUT)"' $< -o $@ $(CV) -lpthread

equiv: equiv_gate
	$(MAKE) -C ../../detector check
	./run_equiv.sh

clean:
	rm -f pace_sim pace_sim.c equiv_gate gate_detector_nomain.cpp *.out *.cmp

.PHONY: all pace equiv clean
