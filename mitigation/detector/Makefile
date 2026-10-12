# GazeGuard mitigation detector (epilepsy_monitor), read by overlay_guard.

CXX ?= g++

all: epilepsy_monitor

epilepsy_monitor: detector.cpp
	$(CXX) -O2 -std=c++17 $< -o $@ $$(pkg-config --cflags --libs opencv4) -lpthread

clean:
	rm -f epilepsy_monitor

.PHONY: all clean
