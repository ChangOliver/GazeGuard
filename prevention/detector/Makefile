# GazeGuard prevention detector (gate_detector).
#
#   make          build gate_detector
#   make check    verify the proof-carrying core and the gamma table against
#                 PRISM's own source (fetched from the PRISM artifact)

CXX ?= g++

all: gate_detector

gate_detector: detector.cpp ../flip_gate/flip_gate_uapi.h
	$(CXX) -O3 -std=c++17 $< -o $@ $$(pkg-config --cflags --libs opencv4) -lpthread

check:
	./check_prism_core.sh

clean:
	rm -f gate_detector

.PHONY: all check clean
