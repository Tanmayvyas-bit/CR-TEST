CXX      ?= g++
CXXFLAGS ?= -std=c++17 -O2 -Wall -Wextra -Wno-unused-parameter
CAPTURE  ?= ../../substation_1_data (6).csv

.PHONY: test clean

test: test_wire_format
	./test_wire_format "$(CAPTURE)"

test_wire_format: test_wire_format.cpp ../dtms/measurement.h ../dtms/ct_scale.h ../dtms/wire_format.h
	$(CXX) $(CXXFLAGS) -o $@ test_wire_format.cpp

clean:
	rm -f test_wire_format
